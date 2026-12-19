// playbook.cpp - Angkol 2k PLAY tab
//
// Lets the user pick an offensive play or a defensive set from a tab and makes the AI run it. Offline single-player.
//
// How it works (all through the game's own exported functions, resolved by name with dlsym):
//   * Requests are queued by the UI (render thread) and executed on the game's coach tick, CCH_UpdateCoaches(float),
//     which runs on the game's AI thread - so the game functions are never called from the wrong thread.
//   * OFFENSE: 3 quick plays (pick and roll / isolation / post up) + the default quick play + up to 12 plays of the team's
//     playbook. A play is called with Playbook_HandleOffensePlayCalled(team, callId, ballHandlerPosition) once
//     Play_IsPlayIdValidToRun(id) says the play can start and the user's team is on offense. The game's coach tick then
//     sets the play up and raises EVT_OffensivePlayCalled itself.
//     Quick-play ids: bits 4-19 = quick-play index, bits 20-22 = position of the ball holder, bits 23-25 = 2nd player's position.
//     The game only starts a quick play while the real ball holder is the player at the first position.
//   * DEFENSE: 8 sets (man, 2-3, 3-2, 1-3-1 zone, half/full press, half/full trap). A set is called with
//     Playbook_HandleDefensePlayCalled(team, (idx << 4) | 7) + CCH_SetupTeamDefenseNoDelay(), then locked so the AI's own
//     picker (Def_Call{Fullcourt,Halfcourt,Transition}Set) keeps returning it until it is released.
//
// Everything here was written from the game's function names/signatures and call order; nothing is copied from any
// other mod. Untested on device - check the log lines starting with "[PB]" (logcat tag 2KDisplayFX-PB).
#include "playbook.h"
#include "imgui.h"
#include "And64InlineHook.hpp"

#include <android/log.h>
#include <atomic>
#include <dlfcn.h>
#include <fcntl.h>
#include <float.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PBTAG "2KDisplayFX-PB"
static char PB_GAME_LIB[320] = "libnba2k20_clean_opt.so";
static void (*s_log)(const char *) = nullptr;

static void pblog(const char *fmt, ...) {
  char b[300];
  va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
  char l[330]; snprintf(l, sizeof l, "[PB] %s", b);
  if (s_log) s_log(l); else __android_log_print(ANDROID_LOG_INFO, PBTAG, "%s", l);
}

// ---------------------------------------------------------------- game functions
static int      (*f_CtrlTeam)(int)            = nullptr;   // GlobalData_GetControllerTeam(int) -> 1 / 2 when that pad controls a team
static int      (*f_IsLocal)(int)             = nullptr;   // PresentationUtil_IsTeamLocal(bool)
static void    *(*f_GetTeam)(int)             = nullptr;   // AI_GetTeam(PLAYERDATA_TEAM) -> AI_TEAM*
static unsigned (*f_PbDefSet)(int)            = nullptr;   // Playbook_GetDefenseSet(PLAYBOOK_DEFENSE) -> DEF_SET
static void     (*f_HandleDef)(void *, unsigned) = nullptr;           // Playbook_HandleDefensePlayCalled(AI_TEAM*, id)
static void     (*f_HandleOff)(void *, unsigned, int) = nullptr;      // Playbook_HandleOffensePlayCalled(AI_TEAM*, id, pos)
static void     (*f_DefNoDelay)()             = nullptr;   // CCH_SetupTeamDefenseNoDelay()
static int      (*f_CurSet)(void *)           = nullptr;   // Def_GetCurrentSet(AI_TEAM*)
static int      (*f_IsPress)(int)             = nullptr;   // Def_IsBackcourtPressureSet(DEF_SET)
static unsigned (*f_GetPlay)(int, int)        = nullptr;   // Playbook_GetPlay(PLAYBOOK_ID, PLAY_SLOT) -> play id
static unsigned (*f_QpId)(int)                = nullptr;   // Playbook_GetPlayIdFromQuickPlay(QUICK_PLAY)
static unsigned (*f_IdCrc)(unsigned)          = nullptr;   // Playbook_GetIdNameCRC(id)
static int      (*f_TeamPb)(int)              = nullptr;   // PlaybookAssign_InGame_GetPlaybookID(PLAYERDATA_TEAM)
static void    *(*f_PlayFromId)(unsigned)     = nullptr;   // Play_GetPlayFromId(id) -> PLAY*
static int      (*f_IsInbounds)(const void *) = nullptr;   // Play_IsPlayInbounds(const PLAY*)
static int      (*f_ValidRun)(unsigned)       = nullptr;   // Play_IsPlayIdValidToRun(id)
static void     (*f_SetOffPc)(int)            = nullptr;   // GlobalData_SetOffPlaycall(AUTO_MANUAL)   1 = manual
static void     (*f_SetDefPc)(int)            = nullptr;   // GlobalData_SetDefPlaycall(AUTO_MANUAL)
static void     (*f_SetVision)(int)           = nullptr;   // GlobalData_SetPlayVision(SHOWTYPE)
static void     (*f_SetVisionMode)(int)       = nullptr;   // GlobalData_SetPlayVisionDisplayMode(mode)
static void     (*f_SetMsgs)(int)             = nullptr;   // GlobalData_SetPlaycallMessages(SHOWTYPE)
static int      (*f_InProgress)()             = nullptr;   // Game_IsInProgress()
static int      (*f_IsPaused)()               = nullptr;   // Game_IsPaused() / Game_IsGamePaused()
static void    *(*f_BallHandler)()            = nullptr;   // Cch_GetPlayerGameBallHandlerOrPassReceiver() -> AI_PLAYER* (who holds the ball / receives the pass)
static void    *(*f_VCLocalize)()             = nullptr;   // VCLocalize() -> the localized-string table the game's UI reads from
static const char16_t *(*f_LocGet)(void *, unsigned) = nullptr;   // VCLOCALIZE::GetString(string_crc) -> UTF-16 text, null if the key is unknown
static unsigned (*f_ActiveId)()               = nullptr;   // CCH_GetActivePlayId(): id of the play the coaches are setting up / running
static void     *g_refData                    = nullptr;   // gRef_Data (exported data): +0x50 = AI_TEAM* on offense, +0x58 = on defense

static inline bool B(int r) { return (r & 1) != 0; }       // the game's bools only guarantee the low bit

template <class T> static void sym(void *h, const char *name, T &out) { out = (T)dlsym(h, name); }

// ---------------------------------------------------------------- safe memory read (EFAULT instead of a crash)
static bool safe_read(const void *p, void *out, size_t n) {
  if ((uintptr_t)p < 0x100000) return false;
  static int pfd[2] = {-1, -1};
  if (pfd[0] < 0 && pipe2(pfd, O_NONBLOCK | O_CLOEXEC) != 0) { pfd[0] = pfd[1] = -1; return false; }
  ssize_t w = write(pfd[1], p, n);
  if (w != (ssize_t)n) { char junk[64]; if (w > 0) (void)!read(pfd[0], junk, sizeof junk); return false; }
  return read(pfd[0], out, n) == (ssize_t)n;
}

// ---------------------------------------------------------------- state
#define PB_MAXP 64                                           // most offense entries per side: 4 quick plays + the playbook
struct OffSlot { unsigned id; unsigned crc; char name[32]; };
static OffSlot g_off[2][PB_MAXP];
static int g_offN[2] = {0, 0};
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;     // guards g_off / g_offN / g_msg
static char g_msg[96] = "";

static const char *DEFNAME[8] = {"MAN-TO-MAN", "2-3 ZONE", "3-2 ZONE", "1-3-1 ZONE", "HALF PRESS", "FULL PRESS", "HALF TRAP", "FULL TRAP"};
static const int   SLOT2IDX[8] = {0, 1, 2, 3, 4, 6, 5, 7};   // slot -> PLAYBOOK_DEFENSE index
static unsigned    g_defSet[8] = {1, 2, 4, 6, 0xb, 0xd, 0xe, 0x10};   // slot -> DEF_SET (refreshed from the game at init)
static const unsigned QP_DEFAULT[4] = {0x05, 0x15, 0x25, 0x35};

static std::atomic<int> q_off(-1), q_def(-1), q_side(-1);    // queued row / slot / side (-1 = none)
static std::atomic<unsigned long long> q_offExp(0), q_defExp(0);
static std::atomic<unsigned long long> g_tick(0);
static std::atomic<void *> g_lockTeam(nullptr);
static std::atomic<int> g_lockSet(0), g_lockSlot(-1);
static std::atomic<unsigned long long> g_lockUntil(0);
static std::atomic<bool> g_relDef(false), g_forceBuild(false);
static std::atomic<bool> g_pausedFlag(false);                // Game_IsPaused() as seen by the last coach tick
static std::atomic<bool> g_editAny(false);                   // cfg editany=1: picking plays is allowed any time
static std::atomic<long long> g_lastTickMs(0);               // when the coach tick last ran (it idles while paused / in a timeout)
static std::atomic<long long> g_uiTouch(0);                  // last time the bar OR the closed-state hook was drawn (ms)
static std::atomic<long long> g_barTouch(0);                 // last time the OPEN bar was drawn (ms)
static std::atomic<int> g_curSide(-1);                       // side detected by the last pump
static std::atomic<int> g_sideSel(0);                        // 0 auto, 1 = side 0, 2 = side 1
static bool g_ready = false;

static long long now_ms() { timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; }
static void setmsg(const char *fmt, ...) {
  char b[96];
  va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
  pthread_mutex_lock(&g_mu); snprintf(g_msg, sizeof g_msg, "%s", b); pthread_mutex_unlock(&g_mu);
}

// ---------------------------------------------------------------- which side does the user control?
// 0 / 1 = the team index the user controls, -1 = unknown. GetControllerTeam(pad) returns 1 or 2 for the controlled team.
static int detect_side() {
  int sel = g_sideSel.load();
  if (sel == 1) return 0;
  if (sel == 2) return 1;
  if (f_CtrlTeam) {
    for (int pad = 0; pad < 10; pad++) {
      int t = f_CtrlTeam(pad);
      if (t == 1) return 0;
      if (t == 2) return 1;
    }
  }
  if (f_IsLocal) {
    bool l1 = B(f_IsLocal(1)), l0 = B(f_IsLocal(0));
    if (l1 && !l0) return 0;
    if (!l1 && l0) return 1;
  }
  return -1;
}

// Position (0..4) of the player who really has the ball (or is receiving a pass), or -1 if nobody does / unreadable.
// The game starts a quick play only when the ball holder IS the play's first player, so this must be the real ball holder,
// not the AI's "designated" play ball handler (team->orders+0x38, picked at the start of the possession, can be stale).
static int ball_handler_pos() {
  static int failLogs = 0;
  if (!f_BallHandler) return -1;
  void *pl = f_BallHandler();
  unsigned pos = 99;
  if (!pl || (uintptr_t)pl < 0x100000 || !safe_read((char *)pl + 2952, &pos, sizeof pos) || pos >= 5) {   // AI_PLAYER::position
    if (failLogs++ < 3) pblog("pos: no ball handler (player=%p value=%u)", pl, pos);
    return -1;
  }
  return (int)pos;
}

// the team that is on offense right now (the game only accepts offense play calls for this team), or null
static void *offense_team() {
  void *t = nullptr;
  if (!g_refData || !safe_read((char *)g_refData + 0x50, &t, sizeof t) || (uintptr_t)t < 0x100000) return nullptr;
  return t;
}

// ---------------------------------------------------------------- real play names
// The game keeps every play name as a localized string keyed by Playbook_GetIdNameCRC(id), the same crc its own banner uses.
// Returns false (caller keeps the "PLAY xxxx" label) if the key is unknown or the text is not readable.
static bool real_name(unsigned crc, char *out, size_t cap) {
  if (!crc || !f_VCLocalize || !f_LocGet || cap < 2) return false;
  void *loc = f_VCLocalize();
  if (!loc) return false;
  const char16_t *w = f_LocGet(loc, crc);
  if (!w || (uintptr_t)w < 0x100000) return false;
  char16_t buf[40]; memset(buf, 0, sizeof buf);
  if (!safe_read(w, buf, 32 * sizeof(char16_t))) {                  // string near the end of a page: read it one char at a time
    for (int i = 0; i < 32; i++) { if (!safe_read(w + i, &buf[i], sizeof(char16_t))) return false; if (!buf[i]) break; }
  }
  size_t n = 0; int bad = 0;
  for (int i = 0; i < 32 && buf[i] && n + 1 < cap; i++) {
    char16_t c = buf[i];
    if (c == 0xA0) c = ' ';
    if (c < 0x20 || c > 0x7e) { c = '?'; bad++; }                   // the overlay font is ASCII only
    out[n++] = (char)c;
  }
  while (n > 0 && out[n - 1] == ' ') n--;
  out[n] = 0;
  return n > 0 && bad * 2 < (int)n;
}

// ---------------------------------------------------------------- did the game accept the call?
// After a call, CCH_GetActivePlayId() should become the id we sent once the coach tick has set the play up.
static std::atomic<unsigned> v_expect(0);
static std::atomic<long long> v_startMs(0);
static std::atomic<int> v_stage(0);
static char v_name[32] = "";
static void verify_tick() {
  static const long long AT[4] = {300, 1000, 2500, 5000};            // ms after the call
  const unsigned want = v_expect.load();
  if (!want) return;
  if (!f_ActiveId) { v_expect = 0; return; }
  const long long dt = now_ms() - v_startMs.load();
  const int st = v_stage.load();
  if (st >= 4 || dt < AT[st]) return;
  const unsigned act = f_ActiveId();
  v_stage = st + 1;
  if (act == want) {
    pblog("verify: ACCEPTED active=0x%x expected=0x%x (+%lldms)", act, want, dt);
    setmsg("OFF: %s - accepted", v_name);
    v_expect = 0;
  } else if (st == 3) {
    pblog("verify: NOT SET UP active=0x%x expected=0x%x (+%lldms)", act, want, dt);
    setmsg("OFF: %s - game did not set it up", v_name);
    v_expect = 0;
  } else {
    pblog("verify: active=0x%x expected=0x%x (+%lldms) ...", act, want, dt);
  }
}

// ---------------------------------------------------------------- offense slot list
static void rebuild_off(int side) {
  if (side < 0 || side > 1 || !f_GetPlay) return;
  OffSlot tmp[PB_MAXP]; memset(tmp, 0, sizeof tmp);
  int n = 0, named = 0;
  // Quick plays (checked against the game's QuickPlay_Setup): 1 = pick and roll, 2 = isolation, 3 = post up.
  // QUICK_PLAY 4 (id 0x35) is rejected by the game's setup and can never start, so it is not offered.
  // The 4th entry is id 0x45 = QUICK_PLAY 0, the game's default quick play (it does not need a matching ball handler).
  static const char *QPNAME[4] = {"QUICK: PICK & ROLL", "QUICK: ISOLATION", "QUICK: POST UP", "QUICK: DEFAULT"};
  for (int q = 0; q < 4; q++) {
    unsigned id = 0;
    if (q < 3) { id = f_QpId ? f_QpId(q + 1) : 0; if (!id) id = QP_DEFAULT[q]; }
    else id = 0x45;
    tmp[n].id = id;
    tmp[n].crc = f_IdCrc ? f_IdCrc(id) : 0;
    snprintf(tmp[n].name, sizeof tmp[n].name, "%s", QPNAME[q]);
    n++;
  }
  int teamPb = f_TeamPb ? f_TeamPb(side) : 0;
  int pbs[2] = {teamPb > 0 ? teamPb : 0x21, 5};                     // the team's playbook, then the general one
  for (int b = 0; b < 2 && n < PB_MAXP; b++) {
    for (int s = 0; s < 63 && n < PB_MAXP; s++) {
      unsigned id = f_GetPlay(pbs[b], s);
      if (!id) continue;
      unsigned low = id & 0xf;
      if (low < 1 || low > 4) continue;                             // only the normal half-court play types
      if (f_PlayFromId && f_IsInbounds) {                           // skip inbound plays
        void *pl = f_PlayFromId(id);
        if (pl && (uintptr_t)pl >= 0x100000 && B(f_IsInbounds(pl))) continue;
      }
      bool dup = false;
      for (int k = 0; k < n; k++) if (tmp[k].id == id) { dup = true; break; }
      if (dup) continue;
      tmp[n].id = id;
      tmp[n].crc = f_IdCrc ? f_IdCrc(id) : 0;
      if (!real_name(tmp[n].crc, tmp[n].name, sizeof tmp[n].name))
        snprintf(tmp[n].name, sizeof tmp[n].name, "PLAY %04X", tmp[n].crc & 0xffff);   // fallback when the game has no text for it
      else named++;
      n++;
    }
  }
  pthread_mutex_lock(&g_mu);
  memcpy(g_off[side], tmp, sizeof tmp); g_offN[side] = n;
  pthread_mutex_unlock(&g_mu);
  static bool logged[2] = {false, false};                           // once per side: show what the name lookup produced
  if (!logged[side] && n > 4) {
    logged[side] = true;
    pblog("play names side=%d: %d of %d resolved (localize=%p getString=%p)", side, named, n - 4, (void *)f_VCLocalize, (void *)f_LocGet);
    for (int k = 4; k < n; k++) pblog("  play id=0x%x crc=0x%x name=%s", tmp[k].id, tmp[k].crc, tmp[k].name);
  }
}

// ---------------------------------------------------------------- execution (on the coach tick)
static void exec_off(int side, int row) {
  OffSlot s;
  pthread_mutex_lock(&g_mu);
  if (row < 0 || row >= g_offN[side]) { pthread_mutex_unlock(&g_mu); q_off = -1; return; }
  s = g_off[side][row];
  pthread_mutex_unlock(&g_mu);
  if (!s.id || !f_HandleOff) { q_off = -1; return; }
  if (f_ValidRun && !B(f_ValidRun(s.id))) { setmsg("waiting: %s needs a live ball / inbound", s.name); return; }
  void *team = f_GetTeam ? f_GetTeam(side) : nullptr;
  if (!team) { setmsg("no team object for side %d", side); q_off = -1; return; }
  // the game silently ignores an offense call for a team that is not on offense: wait until it is (the request expires)
  void *off = offense_team();
  if (off && off != team) { setmsg("waiting: your team is not on offense"); return; }
  const bool quick = (s.id & 0xf) == 5;
  int pos = 0;
  unsigned callId = s.id;
  if (quick) {                                                      // quick-play ids carry two positions: bits 20-22 and 23-25
    pos = ball_handler_pos();
    if (pos < 0) { setmsg("waiting: %s needs a player with the ball", s.name); return; }
    const unsigned pos2 = (pos == 4) ? 3u : 4u;                     // 2nd player: the big man (PF when the big man has the ball)
    callId = (s.id & 0xFFFFFu) | ((unsigned)pos << 20) | (pos2 << 23);
  } else {
    pos = ball_handler_pos();
    if (pos < 0) pos = 0;
  }
  if (f_SetOffPc) f_SetOffPc(1);                                    // manual play calling, no on-screen spam
  if (f_SetVision) f_SetVision(0);
  if (f_SetVisionMode) f_SetVisionMode(1);
  if (f_SetMsgs) f_SetMsgs(0);
  // The game starts the play itself from its coach tick and raises EVT_OffensivePlayCalled on its own, so only the call is made here.
  f_HandleOff(team, callId, pos);
  snprintf(v_name, sizeof v_name, "%s", s.name);
  v_stage = 0; v_startMs = now_ms(); v_expect = callId;             // verify_tick() reports whether the game accepted it
  q_off = -1;
  setmsg("OFF: %s", s.name);
  pblog("offense side=%d row=%d id=0x%x callId=0x%x pos=%d team=%p offTeam=%p", side, row, s.id, callId, pos, team, off);
}

static void exec_def(int side, int slot) {
  if (slot < 0 || slot > 7 || !f_HandleDef) { q_def = -1; return; }
  void *team = f_GetTeam ? f_GetTeam(side) : nullptr;
  if (!team) { setmsg("no team object for side %d", side); q_def = -1; return; }
  const int idx = SLOT2IDX[slot];
  if (f_SetDefPc) f_SetDefPc(1);
  if (f_SetVision) f_SetVision(0);
  if (f_SetVisionMode) f_SetVisionMode(1);
  if (f_SetMsgs) f_SetMsgs(0);
  f_HandleDef(team, 7u | ((unsigned)idx << 4));
  if (f_DefNoDelay) f_DefNoDelay();
  int post = f_CurSet ? f_CurSet(team) : -1;
  g_lockTeam = team; g_lockSlot = slot; g_lockSet = (int)g_defSet[slot];
  g_lockUntil = g_tick.load() + 21600ull;                           // ~ a few minutes of game ticks, or until released
  q_def = -1;
  setmsg("DEF: %s", DEFNAME[slot]);
  pblog("defense side=%d slot=%d (%s) idx=%d reqSet=0x%x postSet=0x%x team=%p", side, slot, DEFNAME[slot], idx, g_defSet[slot], post, team);
}

static void pb_pump() {
  verify_tick();
  const long long nowMs = now_ms();
  const bool uiOpen = nowMs - g_uiTouch.load() < 1500;              // the overlay is alive (bar open, or closed and waiting for a double tap)
  const bool barOpen = nowMs - g_barTouch.load() < 1500;            // the bar itself is showing
  const bool pend = q_off.load() >= 0 || q_def.load() >= 0 || g_relDef.load();
  if (!uiOpen && !pend) return;
  const unsigned long long now = g_tick.load();
  // v1.6: the side is looked up every 20 ticks, not on every tick (up to 10 game calls each); a pending request always looks it up fresh
  static unsigned long long lastDetect = 0; static int side = -1;
  if (pend || barOpen || side < 0 || now - lastDetect >= 20 || g_forceBuild.load()) { side = detect_side(); lastDetect = now; }
  g_curSide = side;
  if (g_relDef.exchange(false)) {                                   // "release": give the AI its own defense back
    g_lockSet = 0; g_lockTeam = nullptr; g_lockSlot = -1;
    if (f_SetDefPc) f_SetDefPc(0);
    setmsg("defense released (auto)");
  }
  // v1.6: the play list is rebuilt when it is empty, when the team button was pressed, about every 240 ticks while the bar is open (so it
  // follows a playbook change) and only about every 1800 ticks while it is closed (it just has to be ready for the next double tap)
  static unsigned long long lastBuild = 0;
  if (uiOpen && side >= 0) {
    const unsigned long long every = barOpen ? 240ull : 1800ull;
    if (g_forceBuild.exchange(false) || g_offN[side] == 0 || now - lastBuild >= every) { rebuild_off(side); lastBuild = now; }
  }
  const bool pausedNow = f_IsPaused && B(f_IsPaused());
  g_pausedFlag = pausedNow;
  const bool live = (!f_InProgress || B(f_InProgress())) && !pausedNow;
  int qo = q_off.load();
  if (qo >= 0) {
    if (now > q_offExp.load()) { q_off = -1; setmsg("offense call expired"); }
    else if (live && side >= 0 && q_side.load() == side) exec_off(side, qo);
  }
  int qd = q_def.load();
  if (qd >= 0) {
    if (now > q_defExp.load()) { q_def = -1; setmsg("defense call expired"); }
    else if (live && side >= 0 && q_side.load() == side) exec_def(side, qd);
  }
}

// ---------------------------------------------------------------- hooks
static void (*orig_cch)(float) = nullptr;
static int (*orig_defFull)(void *) = nullptr;
static int (*orig_defHalf)(void *) = nullptr;
static int (*orig_defTrans)(void *) = nullptr;

static void hk_cch(float dt) {
  g_tick.fetch_add(1);
  g_lastTickMs = now_ms();
  pb_pump();
  if (orig_cch) orig_cch(dt);
}

// the AI's own "which defensive set now?" pickers: while a set is locked for this team, return it
// (press/trap sets belong to the full-court picker, everything else to the half-court / transition ones)
static bool locked_for(void *team, int &set) {
  set = g_lockSet.load();
  return team && set != 0 && team == g_lockTeam.load() && g_tick.load() <= g_lockUntil.load();
}
static int hk_defFull(void *team) {
  int set;
  if (locked_for(team, set) && f_IsPress && B(f_IsPress(set))) return set;
  return orig_defFull ? orig_defFull(team) : 0;
}
static int hk_defHalf(void *team) {
  int set;
  if (locked_for(team, set) && !(f_IsPress && B(f_IsPress(set)))) return set;
  return orig_defHalf ? orig_defHalf(team) : 0;
}
static int hk_defTrans(void *team) {
  int set;
  if (locked_for(team, set) && !(f_IsPress && B(f_IsPress(set)))) return set;
  return orig_defTrans ? orig_defTrans(team) : 0;
}

static bool hook1(void *h, const char *name, void *repl, void **orig) {
  void *p = dlsym(h, name);
  if (!p) { pblog("hook %s: symbol not found", name); return false; }
  A64HookFunction(p, repl, orig);
  pblog("hook %s: ok", name);
  return true;
}

void pb_init(const char *gameLib, void (*logfn)(const char *)) {
  if (g_ready) return;
  s_log = logfn;
  pblog("playbook module v1.6");
  if (gameLib && gameLib[0]) snprintf(PB_GAME_LIB, sizeof PB_GAME_LIB, "%s", gameLib);
  void *h = dlopen(PB_GAME_LIB, RTLD_NOW | RTLD_NOLOAD);
  if (!h) { pblog("game library not loaded (%s)", PB_GAME_LIB); return; }
  sym(h, "_Z28GlobalData_GetControllerTeami", f_CtrlTeam);
  sym(h, "_Z28PresentationUtil_IsTeamLocal5_bool", f_IsLocal);
  sym(h, "_Z10AI_GetTeam15PLAYERDATA_TEAM", f_GetTeam);
  sym(h, "_Z22Playbook_GetDefenseSet16PLAYBOOK_DEFENSE", f_PbDefSet);
  sym(h, "_Z32Playbook_HandleDefensePlayCalledP7AI_TEAMj", f_HandleDef);
  sym(h, "_Z32Playbook_HandleOffensePlayCalledP7AI_TEAMj18AI_PLAYER_POSITION", f_HandleOff);
  sym(h, "_Z27CCH_SetupTeamDefenseNoDelayv", f_DefNoDelay);
  sym(h, "_Z17Def_GetCurrentSetP7AI_TEAM", f_CurSet);
  sym(h, "_Z26Def_IsBackcourtPressureSet7DEF_SET", f_IsPress);
  sym(h, "_Z16Playbook_GetPlay11PLAYBOOK_ID9PLAY_SLOT", f_GetPlay);
  sym(h, "_Z31Playbook_GetPlayIdFromQuickPlay10QUICK_PLAY", f_QpId);
  sym(h, "_Z21Playbook_GetIdNameCRCj", f_IdCrc);
  sym(h, "_Z35PlaybookAssign_InGame_GetPlaybookID15PLAYERDATA_TEAM", f_TeamPb);
  sym(h, "_Z18Play_GetPlayFromIdj", f_PlayFromId);
  sym(h, "_Z19Play_IsPlayInboundsPK4PLAY", f_IsInbounds);
  sym(h, "_Z23Play_IsPlayIdValidToRunj", f_ValidRun);
  sym(h, "_Z25GlobalData_SetOffPlaycall30GLOBALDATA_SETTING_AUTO_MANUAL", f_SetOffPc);
  sym(h, "_Z25GlobalData_SetDefPlaycall30GLOBALDATA_SETTING_AUTO_MANUAL", f_SetDefPc);
  sym(h, "_Z24GlobalData_SetPlayVision19GLOBALDATA_SHOWTYPE", f_SetVision);
  sym(h, "_Z35GlobalData_SetPlayVisionDisplayMode34GLOBALDATA_PLAYVISION_DISPLAY_MODE", f_SetVisionMode);
  sym(h, "_Z30GlobalData_SetPlaycallMessages19GLOBALDATA_SHOWTYPE", f_SetMsgs);
  sym(h, "_Z17Game_IsInProgressv", f_InProgress);
  sym(h, "_Z13Game_IsPausedv", f_IsPaused);
  if (!f_IsPaused) sym(h, "_Z17Game_IsGamePausedv", f_IsPaused);
  sym(h, "_Z42Cch_GetPlayerGameBallHandlerOrPassReceiverv", f_BallHandler);
  sym(h, "_Z10VCLocalizev", f_VCLocalize);
  sym(h, "_ZN10VCLOCALIZE9GetStringE10string_crc", f_LocGet);
  sym(h, "_Z19CCH_GetActivePlayIdv", f_ActiveId);
  g_refData = dlsym(h, "gRef_Data");

  const bool ok = f_GetTeam && f_HandleOff && f_HandleDef && f_GetPlay;
  pblog("symbols: team=%p handleOff=%p handleDef=%p getPlay=%p ctrl=%p valid=%p press=%p", (void *)f_GetTeam, (void *)f_HandleOff,
        (void *)f_HandleDef, (void *)f_GetPlay, (void *)f_CtrlTeam, (void *)f_ValidRun, (void *)f_IsPress);
  pblog("symbols2: ballHandler=%p refData=%p localize=%p getString=%p activeId=%p", (void *)f_BallHandler, g_refData,
        (void *)f_VCLocalize, (void *)f_LocGet, (void *)f_ActiveId);
  if (!f_BallHandler) pblog("Cch_GetPlayerGameBallHandlerOrPassReceiver missing - quick plays will not start");
  if (!ok) { pblog("required symbols missing - PLAY tab disabled"); return; }

  if (f_PbDefSet) {                                                 // real DEF_SET values for this game build
    for (int s = 0; s < 8; s++) { unsigned v = f_PbDefSet(SLOT2IDX[s]); if (v) g_defSet[s] = v; }
  }
  pblog("def sets: %x %x %x %x %x %x %x %x", g_defSet[0], g_defSet[1], g_defSet[2], g_defSet[3], g_defSet[4], g_defSet[5], g_defSet[6], g_defSet[7]);

  hook1(h, "_Z20Def_CallFullcourtSetP7AI_TEAM", (void *)hk_defFull, (void **)&orig_defFull);
  hook1(h, "_Z20Def_CallHalfcourtSetP7AI_TEAM", (void *)hk_defHalf, (void **)&orig_defHalf);
  hook1(h, "_Z21Def_CallTransitionSetP7AI_TEAM", (void *)hk_defTrans, (void **)&orig_defTrans);
  if (!hook1(h, "_Z17CCH_UpdateCoachesf", (void *)hk_cch, (void **)&orig_cch)) { pblog("coach tick not hooked - PLAY tab disabled"); return; }
  g_ready = true;
}

// ---------------------------------------------------------------- small public helpers
void pb_release_def() { g_relDef = true; }
const char *pb_msg() {
  static char buf[96];
  pthread_mutex_lock(&g_mu); snprintf(buf, sizeof buf, "%s", g_msg); pthread_mutex_unlock(&g_mu);
  return buf;
}

// ---------------------------------------------------------------- UI
// While the small PLAYS button is shown (list closed) the host calls this so the play list keeps loading in the background.
void pb_touch() { g_uiTouch = now_ms(); }

// ---------------------------------------------------------------- the one-line bar
// A slim black and white glass strip: [grip] [OFFENSE|DEFENSE] [ four chips visible, drag left/right for the rest ] [team] [X].
// Everything is drawn by hand so it can be thin and semi transparent. Taps and drags are decided here from the raw touch
// (a press that moves more than a few pixels scrolls the strip and is never a tap).
static inline ImU32 WH(int a) { return IM_COL32(255, 255, 255, a); }
static inline ImU32 BK(int a) { return IM_COL32(0, 0, 0, a); }
struct BRect { float x0, y0, x1, y1; bool in(float x, float y) const { return x >= x0 && x <= x1 && y >= y0 && y <= y1; } };

// ---------------------------------------------------------------- v1.10: favourites (pick 4 offense + 4 defense plays)
// The panel only shows the user's picks. Picking (EDIT) is allowed while the game is paused or in a timeout: the coach tick idles then,
// so "paused flag set, or no coach tick for 0.6 s" is the gate. cfg line `editany=1` lifts the gate.
static char  s_favOff[4][32]; static int s_nFavOff = 0; static bool s_offSet = false;      // names, in the order picked
static int   s_favDef[4];     static int s_nFavDef = 0; static bool s_defSet = false;      // defense slots 0-7
static char  s_favPath[320] = ""; static bool s_favLoaded = false;
static int   s_mode = 0, s_edit = 0, s_pMode = -1, s_pEdit = -1;                           // 0 offense / 1 defense, edit on / off (+ pending changes)
static float s_scroll[2] = {0.f, 0.f}, s_vel = 0.f;

void pb_set_store_path(const char *path) { snprintf(s_favPath, sizeof s_favPath, "%s", path ? path : ""); s_favLoaded = false; }
void pb_set_edit_any(bool on) { g_editAny = on; }

static void load_fav() {
  s_favLoaded = true; s_nFavOff = s_nFavDef = 0; s_offSet = s_defSet = false;
  if (!s_favPath[0]) return;
  FILE *f = fopen(s_favPath, "r"); if (!f) return;
  char line[96];
  while (fgets(line, sizeof line, f)) {
    line[strcspn(line, "\r\n")] = 0;
    if (!strncmp(line, "off=", 4) && line[4] && s_nFavOff < 4) { snprintf(s_favOff[s_nFavOff++], 32, "%s", line + 4); s_offSet = true; }
    else if (!strncmp(line, "def=", 4) && s_nFavDef < 4) { int v = atoi(line + 4); if (v >= 0 && v < 8) { s_favDef[s_nFavDef++] = v; s_defSet = true; } }
  }
  fclose(f);
  pblog("favourites loaded: %d offense, %d defense", s_nFavOff, s_nFavDef);
}
static void save_fav() {
  if (!s_favPath[0]) return;
  FILE *f = fopen(s_favPath, "w"); if (!f) { pblog("could not write %s", s_favPath); return; }
  if (s_offSet) for (int i = 0; i < s_nFavOff; i++) fprintf(f, "off=%s\n", s_favOff[i]);
  if (s_defSet) for (int i = 0; i < s_nFavDef; i++) fprintf(f, "def=%d\n", s_favDef[i]);
  fclose(f);
}
static bool edit_allowed() {
  if (g_editAny.load() || g_pausedFlag.load()) return true;
  const long long lt = g_lastTickMs.load();
  return lt == 0 || now_ms() - lt > 600;
}

// text wrapped onto up to 4 centred lines inside a box; the font shrinks until the longest word and all lines fit
static void box_text(ImDrawList *dl, ImFont *font, float fs, const BRect &r, float padX, ImU32 col, const char *text) {
  const float maxW = (r.x1 - r.x0) - 2.f * padX, maxH = (r.y1 - r.y0) - 2.f * padX;
  char words[16][32]; int nw = 0;
  for (const char *s = text; *s && nw < 16;) {
    while (*s == ' ') s++;
    int n = 0; while (s[n] && s[n] != ' ') n++;
    if (!n) break;
    n = n > 31 ? 31 : n; memcpy(words[nw], s, (size_t)n); words[nw][n] = 0; nw++; s += n;
  }
  char lines[8][128]; int nl = 0; float sz = fs;
  for (int tries = 0; tries < 12; tries++, sz *= 0.9f) {
    nl = 0; bool tooWide = false; lines[0][0] = 0;
    for (int k = 0; k < nw; k++) {
      if (font->CalcTextSizeA(sz, FLT_MAX, 0.f, words[k]).x > maxW) tooWide = true;
      char tryl[128]; snprintf(tryl, sizeof tryl, "%s%s%s", lines[nl], lines[nl][0] ? " " : "", words[k]);
      if (lines[nl][0] && font->CalcTextSizeA(sz, FLT_MAX, 0.f, tryl).x > maxW) {
        if (nl >= 7) break;
        nl++; snprintf(lines[nl], sizeof lines[nl], "%s", words[k]);
      } else snprintf(lines[nl], sizeof lines[nl], "%s", tryl);
    }
    nl++;
    if (!tooWide && nl <= 4 && nl * sz * 1.12f <= maxH) break;
  }
  const float lh = sz * 1.12f;
  float yy = r.y0 + ((r.y1 - r.y0) - nl * lh) * 0.5f + (lh - sz) * 0.5f;
  for (int l = 0; l < nl; l++, yy += lh) {
    const ImVec2 ts = font->CalcTextSizeA(sz, FLT_MAX, 0.f, lines[l]);
    dl->AddText(font, sz, ImVec2(r.x0 + ((r.x1 - r.x0) - ts.x) * 0.5f, yy), col, lines[l]);
  }
}

// layout numbers (all from the screen height): a header row, then a 4-column grid of square boxes.
// Play mode: ONE row with the four picks (+ a RELEASE DEFENSE strip on the defense tab). Edit mode: all plays, 3 rows visible (2 on defense).
#define PB_COLS 4
static void pb_metrics(float H, float &pad, float &gap, float &header, float &box, float &strip) {
  pad = 0.012f * H; gap = 0.010f * H; header = 0.095f * H; box = 0.145f * H; strip = 0.070f * H;
}
static void apply_pending() {
  if (s_pMode >= 0) { s_mode = s_pMode; s_pMode = -1; s_vel = 0.f; }
  if (s_pEdit >= 0) { s_edit = s_pEdit; s_pEdit = -1; s_vel = 0.f; s_scroll[0] = s_scroll[1] = 0.f; }
}
static void panel_rows(int &rows, bool &strip) {
  if (s_edit) { rows = s_mode == 0 ? 3 : 2; strip = false; } else { rows = 1; strip = s_mode == 1; }
}
void pb_panel_size(float W, float H, float &w, float &h) {
  (void)W;
  apply_pending();
  float pad, gap, header, box, stripH; pb_metrics(H, pad, gap, header, box, stripH);
  int rows; bool strip; panel_rows(rows, strip);
  w = 2.f * pad + PB_COLS * box + (PB_COLS - 1) * gap;
  h = 2.f * pad + header + gap + rows * box + (rows - 1) * gap + (strip ? gap + stripH : 0.f);
}

// Draws the panel into the current (borderless, background-less) window, whose size is w x h from pb_panel_size. sc = UI scale.
// closeMenu: set when the user picked a play or pressed X. dragDX/dragDY: how far the grip was dragged this frame.
void pb_bar(float w, float h, float sc, bool &closeMenu, float &dragDX, float &dragDY) {
  g_uiTouch = now_ms(); g_barTouch = g_uiTouch.load();
  dragDX = dragDY = 0.f;
  if (!s_favLoaded) load_fav();
  apply_pending();
  ImGuiIO &io = ImGui::GetIO();
  ImDrawList *dl = ImGui::GetWindowDrawList();
  ImFont *font = ImGui::GetFont();
  const ImVec2 o = ImGui::GetWindowPos();
  const float x0 = o.x, y0 = o.y, x1 = o.x + w, y1 = o.y + h;
  const float fs = ImGui::GetFontSize();
  float pad, gap, headerH, box, stripH; pb_metrics(io.DisplaySize.y, pad, gap, headerH, box, stripH);
  const float slop = 8.f * sc, bw = 1.3f * sc * 0.6f, rr = box * 0.14f;
  const float dt = io.DeltaTime > 0.f ? io.DeltaTime : 1.f / 60.f;
  const int mode = s_mode; const bool editing = s_edit != 0;

  static int zone = 0, pressIdx = -1;                               // what the current press started on
  static float dragDist = 0.f;
  static long long deniedSince = 0;

  // ---- the pause / timeout gate for picking plays
  const bool canEdit = edit_allowed();
  if (editing) {
    if (!canEdit) { if (!deniedSince) deniedSince = now_ms(); if (now_ms() - deniedSince > 1500) { s_pEdit = 0; deniedSince = 0; setmsg("game resumed - your picks are saved"); } }
    else deniedSince = 0;
  } else deniedSince = 0;

  // ---- layout: header row (grip | OFFENSE | DEFENSE | TEAM | EDIT | X), then the grid, then (defense, play mode) the release strip
  int rows; bool hasStrip; panel_rows(rows, hasStrip);
  const float hy0 = y0 + pad, hy1 = hy0 + headerH;
  const BRect grip = {x0 + pad, hy0, x0 + pad + headerH * 0.55f, hy1};
  const BRect xr   = {x1 - pad - headerH * 0.85f, hy0, x1 - pad, hy1};
  const float midX0 = grip.x1 + gap, midX1 = xr.x0 - gap, hbW = (midX1 - midX0 - 3.f * gap) / 4.f;
  const BRect seg0 = {midX0, hy0, midX0 + hbW, hy1};
  const BRect seg1 = {seg0.x1 + gap, hy0, seg0.x1 + gap + hbW, hy1};
  const BRect tm   = {seg1.x1 + gap, hy0, seg1.x1 + gap + hbW, hy1};
  const BRect eb   = {tm.x1 + gap, hy0, midX1, hy1};
  const float gx0 = x0 + pad, gx1 = x1 - pad, gy0 = hy1 + gap, gy1 = gy0 + rows * box + (rows - 1) * gap, viewH = gy1 - gy0;
  const BRect strip = {gx0, gy1 + gap, gx1, gy1 + gap + stripH};
  const float cell = box + gap;

  // ---- data for the current tab
  const int side = g_curSide.load();
  OffSlot snap[PB_MAXP]; int nOff = 0;
  if (mode == 0 && g_ready) {
    pthread_mutex_lock(&g_mu);
    if (side >= 0) { nOff = g_offN[side]; memcpy(snap, g_off[side], sizeof(OffSlot) * (size_t)nOff); }
    pthread_mutex_unlock(&g_mu);
  }
  // effective favourites: the user's picks, or (before the first pick) the first four plays / a default four defenses
  char fo[4][32]; int nfo = 0; int fd[4]; int nfd = 0;
  if (s_offSet) { nfo = s_nFavOff; for (int i = 0; i < nfo; i++) snprintf(fo[i], 32, "%s", s_favOff[i]); }
  else if (mode == 0) { nfo = nOff < 4 ? nOff : 4; for (int i = 0; i < nfo; i++) snprintf(fo[i], 32, "%s", snap[i].name); }
  if (s_defSet) { nfd = s_nFavDef; for (int i = 0; i < nfd; i++) fd[i] = s_favDef[i]; }
  else { static const int DD[4] = {0, 1, 4, 5}; nfd = 4; for (int i = 0; i < 4; i++) fd[i] = DD[i]; }

  // the boxes: lab = text, tgt = offense row / defense slot it calls (-1 = not in this team's playbook)
  const char *lab[PB_MAXP]; int tgt[PB_MAXP]; int N = 0;
  if (g_ready) {
    if (editing) {
      if (mode == 0) { for (int k = 0; k < nOff; k++) { lab[k] = snap[k].name; tgt[k] = k; } N = nOff; }
      else           { for (int k = 0; k < 8; k++) { lab[k] = DEFNAME[k]; tgt[k] = k; } N = 8; }
    } else if (mode == 0) {
      for (int i = 0; i < nfo; i++) { lab[i] = fo[i]; tgt[i] = -1; for (int k = 0; k < nOff; k++) if (!strcmp(snap[k].name, fo[i])) { tgt[i] = k; break; } }
      N = nfo;
    } else { for (int i = 0; i < nfd; i++) { lab[i] = DEFNAME[fd[i]]; tgt[i] = fd[i]; } N = nfd; }
  }
  auto favPos = [&](int k) -> int {                                  // edit mode: 0-3 = position among the picks, -1 = not picked
    if (mode == 0) { for (int i = 0; i < nfo; i++) if (!strcmp(fo[i], snap[k].name)) return i; }
    else           { for (int i = 0; i < nfd; i++) if (fd[i] == k) return i; }
    return -1;
  };
  const int nPicked = mode == 0 ? nfo : nfd;
  const int contentRows = (N + PB_COLS - 1) / PB_COLS;
  const float contentH = contentRows > 0 ? contentRows * cell - gap : 0.f;
  const float maxScroll = fmaxf(0.f, contentH - viewH);
  auto cellRect = [&](int k, float scr) -> BRect {
    const float cx = gx0 + (k % PB_COLS) * cell, cy = gy0 - scr + (k / PB_COLS) * cell;
    return BRect{cx, cy, cx + box, cy + box};
  };
  auto boxAt = [&](float px, float py) -> int {
    for (int k = 0; k < N; k++) if (cellRect(k, s_scroll[mode]).in(px, py)) return k;
    return -1;
  };
  const int qo = q_off.load(), qd = q_def.load(), act = g_lockSlot.load();

  auto choose = [&](int k) {                                         // play mode: call it
    const int t = tgt[k];
    if (t < 0) { setmsg("%s is not in this team's playbook - tap EDIT to change it", lab[k]); return; }
    if (side < 0) { setmsg("no controlled team found - try TEAM: HOME / AWAY"); return; }
    q_side = side;
    if (mode == 0) { q_offExp = g_tick.load() + 1800ull; q_off = t; }
    else           { q_defExp = g_tick.load() + 3600ull; q_def = t; }
    setmsg("NEXT: %s", lab[k]);
    closeMenu = true;
  };
  auto toggle = [&](int k) {                                         // edit mode: pick / unpick (a 5th pick replaces the oldest)
    const int pos = favPos(k);
    if (mode == 0) {
      char nl[4][32]; int n = 0;
      for (int i = 0; i < nfo; i++) if (i != pos) snprintf(nl[n++], 32, "%s", fo[i]);
      if (pos < 0) { if (n >= 4) { for (int i = 1; i < n; i++) memcpy(nl[i - 1], nl[i], 32); n = 3; } snprintf(nl[n++], 32, "%s", snap[k].name); }
      for (int i = 0; i < n; i++) memcpy(s_favOff[i], nl[i], 32);
      s_nFavOff = n; s_offSet = true;
    } else {
      int nl[4]; int n = 0;
      for (int i = 0; i < nfd; i++) if (i != pos) nl[n++] = fd[i];
      if (pos < 0) { if (n >= 4) { for (int i = 1; i < n; i++) nl[i - 1] = nl[i]; n = 3; } nl[n++] = k; }
      for (int i = 0; i < n; i++) s_favDef[i] = nl[i];
      s_nFavDef = n; s_defSet = true;
    }
    save_fav();
  };

  // ---- touch
  const bool down = ImGui::IsMouseDown(0);
  if (ImGui::IsMouseClicked(0)) {
    const float px = io.MouseClickedPos[0].x, py = io.MouseClickedPos[0].y;
    zone = 0; pressIdx = -1; dragDist = 0.f;
    if (xr.in(px, py)) zone = 6;
    else if (eb.in(px, py)) zone = 8;
    else if (tm.in(px, py)) zone = 5;
    else if (seg1.in(px, py)) zone = 4;
    else if (seg0.in(px, py)) zone = 3;
    else if (grip.in(px, py)) zone = 2;
    else if (hasStrip && strip.in(px, py)) zone = 7;
    else if (px >= gx0 && px <= gx1 && py >= gy0 && py <= gy1) { zone = 1; s_vel = 0.f; pressIdx = boxAt(px, py); }
  }
  if (down && zone) {
    dragDist += fabsf(io.MouseDelta.x) + fabsf(io.MouseDelta.y);
    if (zone == 2) { dragDX = io.MouseDelta.x; dragDY = io.MouseDelta.y; }
    if (zone == 1 && dragDist > slop && maxScroll > 0.f) { s_scroll[mode] -= io.MouseDelta.y; s_vel = s_vel * 0.5f + (-io.MouseDelta.y / dt) * 0.5f; }
  }
  if (ImGui::IsMouseReleased(0) && zone) {
    if (dragDist <= slop) {                                         // a tap
      if (zone == 3) s_pMode = 0;
      else if (zone == 4) s_pMode = 1;
      else if (zone == 5) { g_sideSel = (g_sideSel.load() + 1) % 3; g_forceBuild = true; }
      else if (zone == 6) { s_pEdit = 0; closeMenu = true; }
      else if (zone == 7) { g_relDef = true; closeMenu = true; }
      else if (zone == 8) {
        if (editing) s_pEdit = 0;
        else if (canEdit) { s_pEdit = 1; pblog("edit plays: paused=%d idleMs=%lld editany=%d", (int)g_pausedFlag.load(), g_lastTickMs.load() ? now_ms() - g_lastTickMs.load() : -1ll, (int)g_editAny.load()); }
        else setmsg("pick your plays while the game is paused or in a timeout");
      }
      else if (zone == 1 && pressIdx >= 0) { if (editing) toggle(pressIdx); else choose(pressIdx); }
      s_vel = 0.f;
    } else if (zone == 1) {                                         // a flick: let it glide
      s_vel = fminf(5000.f, fmaxf(-5000.f, s_vel));
      if (fabsf(s_vel) < 200.f) s_vel = 0.f;
    }
    zone = 0;
  }
  if (zone != 1) {                                                  // momentum
    if (fabsf(s_vel) > 15.f) { s_scroll[mode] += s_vel * dt; s_vel *= expf(-3.2f * dt); } else s_vel = 0.f;
  }
  if (s_scroll[mode] < 0.f) { s_scroll[mode] = 0.f; s_vel = 0.f; }
  if (s_scroll[mode] > maxScroll) { s_scroll[mode] = maxScroll; s_vel = 0.f; }
  const float scr = s_scroll[mode];
  const bool pressedTap = down && dragDist <= slop;

  // ---- background: dark rounded panel, a faint sheen on top, a thin edge (orange while picking plays)
  const float prr = 14.f * sc;
  dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), BK(226), prr);
  dl->AddRectFilledMultiColor(ImVec2(x0 + prr * 0.4f, y0 + 1.f), ImVec2(x1 - prr * 0.4f, y0 + h * 0.18f), WH(26), WH(26), WH(0), WH(0));
  dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), editing ? IM_COL32(250, 117, 31, 200) : WH(80), prr, 0, bw * 1.4f);

  // grip (three short lines)
  for (int i = -1; i <= 1; i++) {
    const float yy = (grip.y0 + grip.y1) * 0.5f + i * 6.f * sc * 0.7f, cx = (grip.x0 + grip.x1) * 0.5f, hw = (grip.x1 - grip.x0) * 0.32f;
    dl->AddLine(ImVec2(cx - hw, yy), ImVec2(cx + hw, yy), WH(zone == 2 ? 230 : 120), 1.6f * sc * 0.8f);
  }
  const float hrr = headerH * 0.22f, tpad = 5.f * sc;
  // tab switch
  for (int m = 0; m < 2; m++) {
    const BRect &r = m ? seg1 : seg0;
    const bool on = (s_pMode >= 0 ? s_pMode : mode) == m;
    const bool pr = pressedTap && zone == 3 + m;
    dl->AddRectFilled(ImVec2(r.x0, r.y0), ImVec2(r.x1, r.y1), on ? WH(238) : (pr ? WH(60) : WH(20)), hrr);
    if (!on) dl->AddRect(ImVec2(r.x0, r.y0), ImVec2(r.x1, r.y1), WH(85), hrr, 0, bw);
    box_text(dl, font, fs * 0.74f, r, tpad, on ? BK(255) : WH(240), m ? "DEFENSE" : "OFFENSE");
  }
  // team, edit / done, close
  {
    static const char *TL[3] = {"TEAM AUTO", "TEAM HOME", "TEAM AWAY"};
    dl->AddRectFilled(ImVec2(tm.x0, tm.y0), ImVec2(tm.x1, tm.y1), pressedTap && zone == 5 ? WH(60) : WH(20), hrr);
    dl->AddRect(ImVec2(tm.x0, tm.y0), ImVec2(tm.x1, tm.y1), WH(85), hrr, 0, bw);
    box_text(dl, font, fs * 0.74f, tm, tpad, WH(240), TL[g_sideSel.load()]);

    char el[24]; if (editing) snprintf(el, sizeof el, "DONE %d/4", nPicked); else snprintf(el, sizeof el, "EDIT");
    const bool ebOn = editing, ebOk = editing || canEdit;
    const ImU32 ebFill = ebOn ? IM_COL32(250, 117, 31, 235) : (pressedTap && zone == 8 ? WH(60) : (ebOk ? WH(20) : WH(8)));
    dl->AddRectFilled(ImVec2(eb.x0, eb.y0), ImVec2(eb.x1, eb.y1), ebFill, hrr);
    if (!ebOn) dl->AddRect(ImVec2(eb.x0, eb.y0), ImVec2(eb.x1, eb.y1), ebOk ? WH(85) : WH(40), hrr, 0, bw);
    box_text(dl, font, fs * 0.74f, eb, tpad, ebOn ? BK(255) : (ebOk ? WH(240) : WH(95)), el);

    dl->AddRectFilled(ImVec2(xr.x0, xr.y0), ImVec2(xr.x1, xr.y1), pressedTap && zone == 6 ? WH(60) : WH(20), hrr);
    dl->AddRect(ImVec2(xr.x0, xr.y0), ImVec2(xr.x1, xr.y1), WH(85), hrr, 0, bw);
    const float cx = (xr.x0 + xr.x1) * 0.5f, cy = (xr.y0 + xr.y1) * 0.5f, d = (xr.y1 - xr.y0) * 0.22f;
    dl->AddLine(ImVec2(cx - d, cy - d), ImVec2(cx + d, cy + d), WH(240), 1.8f * sc * 0.8f);
    dl->AddLine(ImVec2(cx - d, cy + d), ImVec2(cx + d, cy - d), WH(240), 1.8f * sc * 0.8f);
  }

  // ---- the grid of square boxes
  dl->PushClipRect(ImVec2(gx0 - 1.f, gy0), ImVec2(gx1 + 1.f, gy1), true);
  if (N == 0) {
    const char *msg = !g_ready ? "PLAY not available - see the log" : (mode == 0 && nOff == 0 ? "Loading plays..." : "Tap EDIT to pick your plays");
    const BRect r = {gx0, gy0, gx1, gy0 + box};
    box_text(dl, font, fs * 0.85f, r, tpad, WH(150), msg);
  }
  for (int k = 0; k < N; k++) {
    const BRect r = cellRect(k, scr);
    if (r.y1 < gy0 - 2.f || r.y0 > gy1 + 2.f) continue;
    const bool pr = pressedTap && zone == 1 && pressIdx == k;
    if (editing) {
      const int fp = favPos(k);
      const bool picked = fp >= 0;
      dl->AddRectFilled(ImVec2(r.x0, r.y0), ImVec2(r.x1, r.y1), picked ? WH(238) : (pr ? WH(60) : WH(24)), rr);
      dl->AddRect(ImVec2(r.x0, r.y0), ImVec2(r.x1, r.y1), picked ? IM_COL32(250, 117, 31, 255) : WH(80), rr, 0, picked ? bw * 2.2f : bw);
      box_text(dl, font, fs * 0.80f, r, 7.f * sc, picked ? BK(255) : WH(245), lab[k]);
      if (picked) {                                                 // numbered badge: the order of the picks
        const float bs = box * 0.27f; const BRect br = {r.x0 + 5.f * sc, r.y0 + 5.f * sc, r.x0 + 5.f * sc + bs, r.y0 + 5.f * sc + bs};
        dl->AddRectFilled(ImVec2(br.x0, br.y0), ImVec2(br.x1, br.y1), IM_COL32(250, 117, 31, 255), bs * 0.22f);
        char nb[4]; snprintf(nb, sizeof nb, "%d", fp + 1);
        box_text(dl, font, fs * 0.85f, br, 2.f * sc, BK(255), nb);
      }
    } else {
      const bool queued = mode == 0 ? (tgt[k] >= 0 && qo == tgt[k]) : (tgt[k] >= 0 && qd == tgt[k]);
      const bool active = mode == 1 && tgt[k] >= 0 && act == tgt[k] && g_lockSet.load() != 0;
      const bool missing = tgt[k] < 0;
      const ImU32 fill = queued ? WH(238) : (active ? WH(70) : (pr ? WH(60) : (missing ? WH(10) : WH(24))));
      dl->AddRectFilled(ImVec2(r.x0, r.y0), ImVec2(r.x1, r.y1), fill, rr);
      dl->AddRect(ImVec2(r.x0, r.y0), ImVec2(r.x1, r.y1), queued ? WH(255) : (active ? WH(215) : (missing ? WH(45) : WH(80))), rr, 0, active ? bw * 1.8f : bw);
      box_text(dl, font, fs * 0.80f, r, 7.f * sc, queued ? BK(255) : (missing ? WH(100) : WH(245)), lab[k]);
    }
  }
  dl->PopClipRect();
  const float fh = 26.f * sc;                                       // fade the edges so it is clear there is more to scroll to
  if (scr > 2.f) dl->AddRectFilledMultiColor(ImVec2(gx0, gy0), ImVec2(gx1, gy0 + fh), BK(200), BK(200), BK(0), BK(0));
  if (scr < maxScroll - 2.f) dl->AddRectFilledMultiColor(ImVec2(gx0, gy1 - fh), ImVec2(gx1, gy1), BK(0), BK(0), BK(190), BK(190));
  if (maxScroll > 0.f) {                                            // position line on the right edge
    const float tx = x1 - pad * 0.55f, th = fmaxf(24.f * sc, viewH * viewH / contentH);
    const float ty = gy0 + (viewH - th) * (scr / maxScroll);
    dl->AddRectFilled(ImVec2(tx, gy0), ImVec2(tx + 1.5f * sc, gy1), WH(30));
    dl->AddRectFilled(ImVec2(tx, ty), ImVec2(tx + 1.5f * sc, ty + th), WH(150));
  }
  if (hasStrip) {                                                   // defense tab, play mode: give the AI its own defense back
    const bool pr = pressedTap && zone == 7;
    dl->AddRectFilled(ImVec2(strip.x0, strip.y0), ImVec2(strip.x1, strip.y1), pr ? WH(60) : WH(20), hrr);
    dl->AddRect(ImVec2(strip.x0, strip.y0), ImVec2(strip.x1, strip.y1), WH(85), hrr, 0, bw);
    box_text(dl, font, fs * 0.74f, strip, tpad, WH(240), "RELEASE DEFENSE");
  }
}
