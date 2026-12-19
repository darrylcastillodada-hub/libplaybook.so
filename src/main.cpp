// libplaybook - standalone PLAY overlay for the repacked NBA 2K mobile game (offline single-player).
//
// This library does not depend on libdisplayfx. It
//   * finds the game library by looking for the game's own play-call functions,
//   * patches the game library's import slots (GOT) for eglSwapBuffers and AInputQueue_getEvent - the same slots other
//     mods patch, so the hooks chain instead of fighting (no inline hook on libEGL, which the mod menu also uses),
//   * draws a one-line play bar (opened / closed with a double tap on the RIGHT side of the screen, above the buttons) and feeds it touches,
//   * hands the real work to playbook.cpp (queued plays/defensive sets run on the game's coach tick).
//
// Log: Android/data/<package>/files/2kplaybook.log (and logcat, tag 2KPlaybook). Lines from the play-call part start with [PB].
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/input.h>
#include <android/log.h>
#include <dlfcn.h>
#include <float.h>
#include <math.h>
#include <jni.h>
#include <link.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <atomic>
#include <set>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_impl_opengl3.h"
#include "gesture.h"
#include "playbook.h"

#define TAG "2KPlaybook"

// ---------------------------------------------------------------- logging
static char g_logPath[300] = "";
static pthread_mutex_t g_logmu = PTHREAD_MUTEX_INITIALIZER;

static void init_log_path() {                       // the package name is the process name in /proc/self/cmdline
  if (g_logPath[0]) return;
  char pkg[200] = "";
  if (FILE *f = fopen("/proc/self/cmdline", "r")) { size_t n = fread(pkg, 1, sizeof pkg - 1, f); pkg[n] = 0; fclose(f); }
  char *colon = strchr(pkg, ':'); if (colon) *colon = 0;
  snprintf(g_logPath, sizeof g_logPath, "/storage/emulated/0/Android/data/%s/files/2kplaybook.log", pkg[0] ? pkg : "com.t2ksports.nba2k20and");
}
static void logf_(const char *fmt, ...) {
  char buf[400];
  va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
  __android_log_print(ANDROID_LOG_INFO, TAG, "%s", buf);
  pthread_mutex_lock(&g_logmu);
  init_log_path();
  if (FILE *f = fopen(g_logPath, "a")) { fprintf(f, "%s\n", buf); fclose(f); }
  pthread_mutex_unlock(&g_logmu);
}

// ---------------------------------------------------------------- screen size (the space touches are reported in)
// The game may render into a smaller buffer than the screen (other mods do that), but touches always arrive in screen
// pixels. So the panel is laid out in screen pixels and only the GL viewport follows the real buffer size.
static int g_dispW = 0, g_dispH = 0;
static bool g_dispFromJni = false;

static bool jni_display_size(int &W, int &H) {
  typedef jint (*GetVMs_t)(JavaVM **, jsize, jsize *);
  GetVMs_t gv = (GetVMs_t)dlsym(RTLD_DEFAULT, "JNI_GetCreatedJavaVMs");
  if (!gv) { void *a = dlopen("libart.so", RTLD_NOW | RTLD_NOLOAD); if (a) gv = (GetVMs_t)dlsym(a, "JNI_GetCreatedJavaVMs"); }
  if (!gv) { void *a = dlopen("libnativehelper.so", RTLD_NOW | RTLD_NOLOAD); if (a) gv = (GetVMs_t)dlsym(a, "JNI_GetCreatedJavaVMs"); }
  JavaVM *vm = nullptr; jsize n = 0;
  if (!gv || gv(&vm, 1, &n) != JNI_OK || n < 1 || !vm) return false;
  JNIEnv *env = nullptr; bool attached = false;
  if (vm->GetEnv((void **)&env, JNI_VERSION_1_6) != JNI_OK) {
    if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return false;
    attached = true;
  }
  bool ok = false;
  do {
    jclass at = env->FindClass("android/app/ActivityThread");
    if (!at || env->ExceptionCheck()) break;
    jmethodID cur = env->GetStaticMethodID(at, "currentApplication", "()Landroid/app/Application;");
    if (!cur || env->ExceptionCheck()) break;
    jobject app = env->CallStaticObjectMethod(at, cur);
    if (!app || env->ExceptionCheck()) break;
    jclass ctxc = env->FindClass("android/content/Context");
    jmethodID gss = ctxc ? env->GetMethodID(ctxc, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;") : nullptr;
    if (!gss || env->ExceptionCheck()) break;
    jstring name = env->NewStringUTF("window");
    jobject wm = env->CallObjectMethod(app, gss, name);
    if (!wm || env->ExceptionCheck()) break;
    jclass wmc = env->FindClass("android/view/WindowManager");
    jmethodID gdd = wmc ? env->GetMethodID(wmc, "getDefaultDisplay", "()Landroid/view/Display;") : nullptr;
    if (!gdd || env->ExceptionCheck()) break;
    jobject disp = env->CallObjectMethod(wm, gdd);
    if (!disp || env->ExceptionCheck()) break;
    jclass dmc = env->FindClass("android/util/DisplayMetrics");
    jmethodID ctor = dmc ? env->GetMethodID(dmc, "<init>", "()V") : nullptr;
    if (!ctor || env->ExceptionCheck()) break;
    jobject dm = env->NewObject(dmc, ctor);
    jclass dc = env->FindClass("android/view/Display");
    jmethodID grm = dc ? env->GetMethodID(dc, "getRealMetrics", "(Landroid/util/DisplayMetrics;)V") : nullptr;
    if (!dm || !grm || env->ExceptionCheck()) break;
    env->CallVoidMethod(disp, grm, dm);
    jfieldID fw = env->GetFieldID(dmc, "widthPixels", "I"), fh = env->GetFieldID(dmc, "heightPixels", "I");
    if (!fw || !fh || env->ExceptionCheck()) break;
    W = env->GetIntField(dm, fw); H = env->GetIntField(dm, fh);
    ok = W > 0 && H > 0;
  } while (false);
  if (env->ExceptionCheck()) env->ExceptionClear();
  if (attached) vm->DetachCurrentThread();
  if (ok && W < H) { int t = W; W = H; H = t; }        // the game is landscape
  return ok;
}

// ---------------------------------------------------------------- how the bar is opened
// The bar opens / closes with a double tap on the right side of the screen, in the free band above the buttons (see gesture.h for the exact zone). Set this to 1 to
// ALSO keep a small PLAYS button on screen while the bar is closed.
#ifndef PB_SHOW_BUTTON
#define PB_SHOW_BUTTON 0
#endif
static std::atomic<bool> g_open(false);                 // the bar is showing (written by the input thread and the render thread)
static DoubleTap g_dt;                                  // the double-tap detector (input thread only)

// optional: Android/data/<package>/files/2kplaybook.cfg with a line  zone=x0,y0,x1,y1  (fractions of the screen, from the top left) moves the
// double-tap zone, e.g. for a custom button layout: zone=0.60,0.15,0.94,0.38
static void load_cfg() {
  char path[320]; snprintf(path, sizeof path, "%s", g_logPath);
  char *dot = strrchr(path, '.');
  if (dot) {
    strcpy(dot, ".cfg");
    if (FILE *f = fopen(path, "r")) {
      char line[160];
      bool customBlocks = false;
      while (fgets(line, sizeof line, f)) {
        float x0, y0, x1, y1; int ea = 0;
        if (sscanf(line, " editany = %d", &ea) == 1) pb_set_edit_any(ea != 0);
        else if (sscanf(line, " zone = %f , %f , %f , %f", &x0, &y0, &x1, &y1) == 4 && x0 >= 0.f && x1 <= 1.f && x0 < x1 && y0 >= 0.f && y1 <= 1.f && y0 < y1) {
          g_dt.zx0 = x0; g_dt.zy0 = y0; g_dt.zx1 = x1; g_dt.zy1 = y1;
        } else if (sscanf(line, " block = %f , %f , %f , %f", &x0, &y0, &x1, &y1) == 4 && x0 >= 0.f && x1 <= 1.f && x0 < x1 && y0 >= 0.f && y1 <= 1.f && y0 < y1) {
          if (!customBlocks) { g_dt.nblk = 0; customBlocks = true; }      // block= lines in the cfg replace the built-in ones
          if (g_dt.nblk < DoubleTap::MAXB) g_dt.blk[g_dt.nblk++] = {x0, y0, x1, y1};
        }
      }
      fclose(f);
    }
  }
  if (dot) { char fav[320]; snprintf(fav, sizeof fav, "%s", g_logPath); char *d2 = strrchr(fav, '.'); if (d2) { strcpy(d2, ".fav"); pb_set_store_path(fav); } }
  logf_("gesture zone: x %.2f-%.2f, y %.2f-%.2f, %d blocked spots", g_dt.zx0, g_dt.zx1, g_dt.zy0, g_dt.zy1, g_dt.nblk);
  for (int i = 0; i < g_dt.nblk; i++) logf_("gesture block %d: x %.2f-%.2f, y %.2f-%.2f", i, g_dt.blk[i].x0, g_dt.blk[i].x1, g_dt.blk[i].y0, g_dt.blk[i].y1);
}

// ---------------------------------------------------------------- touch input
struct TouchEv { int kind; float x, y; bool down; };   // kind 0 = pointer position, 1 = button
static pthread_mutex_t g_inmu = PTHREAD_MUTEX_INITIALIZER;
static std::vector<TouchEv> g_evs;
static bool  g_captured = false;
static float g_rx = 0, g_ry = 0, g_rw = 0, g_rh = 0;   // panel rectangle in screen pixels, set every frame

// returns true when the event belongs to our panel and must not reach the game
static bool handle_input(AInputEvent *ev) {
  if (AInputEvent_getType(ev) != AINPUT_EVENT_TYPE_MOTION) return false;
  if ((AInputEvent_getSource(ev) & AINPUT_SOURCE_TOUCHSCREEN) != AINPUT_SOURCE_TOUCHSCREEN) return false;
  const int act = AMotionEvent_getAction(ev);
  const int a = act & AMOTION_EVENT_ACTION_MASK;
  const float x = AMotionEvent_getX(ev, 0), y = AMotionEvent_getY(ev, 0);
  bool swallow = false;
  pthread_mutex_lock(&g_inmu);
  const float m = 10.f;
  if (a == AMOTION_EVENT_ACTION_DOWN) {
    g_captured = g_rw > 0 && x >= g_rx - m && x <= g_rx + g_rw + m && y >= g_ry - m && y <= g_ry + g_rh + m;
    if (g_captured) { g_evs.push_back({0, x, y, false}); g_evs.push_back({1, x, y, true}); g_dt.reset(); }
    swallow = g_captured;
  } else if (g_captured) {
    if (a == AMOTION_EVENT_ACTION_MOVE) g_evs.push_back({0, x, y, false});
    else if (a == AMOTION_EVENT_ACTION_UP || a == AMOTION_EVENT_ACTION_CANCEL) {
      g_evs.push_back({0, x, y, false});
      g_evs.push_back({1, x, y, false});
      g_evs.push_back({0, -FLT_MAX, -FLT_MAX, false});
      g_captured = false;
    }
    swallow = true;
  }
  pthread_mutex_unlock(&g_inmu);
  // every touch that is not for the bar still goes to the game; it is only watched for a double tap in the gesture zone.
  // The watch follows each finger by its id, so a double tap with the right thumb counts while the left thumb holds the stick.
  if (!swallow && g_dispW > 0 && g_dispH > 0) {
    const float W = (float)g_dispW, H = (float)g_dispH;
    const long long ms = (long long)(AMotionEvent_getEventTime(ev) / 1000000ll);
    const size_t n = AMotionEvent_getPointerCount(ev);
    const size_t ai = (size_t)((act & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >> AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT);
    bool opened = false;
    switch (a) {
      case AMOTION_EVENT_ACTION_DOWN:
        g_dt.down(AMotionEvent_getPointerId(ev, 0), x, y, ms, W, H);
        break;
      case AMOTION_EVENT_ACTION_POINTER_DOWN:
        if (ai < n) g_dt.down(AMotionEvent_getPointerId(ev, ai), AMotionEvent_getX(ev, ai), AMotionEvent_getY(ev, ai), ms, W, H);
        break;
      case AMOTION_EVENT_ACTION_MOVE:
        for (size_t i = 0; i < n; i++) g_dt.move(AMotionEvent_getPointerId(ev, i), AMotionEvent_getX(ev, i), AMotionEvent_getY(ev, i), H);
        break;
      case AMOTION_EVENT_ACTION_UP:
        opened = g_dt.up(AMotionEvent_getPointerId(ev, 0), x, y, ms, H);
        break;
      case AMOTION_EVENT_ACTION_POINTER_UP:
        if (ai < n) opened = g_dt.up(AMotionEvent_getPointerId(ev, ai), AMotionEvent_getX(ev, ai), AMotionEvent_getY(ev, ai), ms, H);
        break;
      case AMOTION_EVENT_ACTION_CANCEL:
        g_dt.cancel();
        break;
    }
    if (opened) g_open = !g_open;
  }
  return swallow;
}

static int32_t (*orig_getEvent)(AInputQueue *, AInputEvent **) = nullptr;
static int32_t hk_getEvent(AInputQueue *q, AInputEvent **ev) {
  for (;;) {
    int32_t r = orig_getEvent(q, ev);
    if (r < 0) return r;
    if (handle_input(*ev)) { AInputQueue_finishEvent(q, *ev, 1); continue; }
    return r;
  }
}

// ---------------------------------------------------------------- ImGui
static EGLContext g_ctx = EGL_NO_CONTEXT;
static bool g_imguiUp = false;
static timespec g_last;
static float g_px = 0.66f, g_py = 0.10f;           // bar position (fraction of the screen); drag the bar's left grip to move it
static const ImVec4 ACC(0.98f, 0.46f, 0.12f, 1.f);

static void imgui_up() {
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO &io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
  ImGuiStyle &st = ImGui::GetStyle();
  st = ImGuiStyle();
  ImGui::StyleColorsDark();
  st.WindowPadding = ImVec2(12, 10); st.FramePadding = ImVec2(8, 5);
  st.ItemSpacing = ImVec2(8, 8);
  st.WindowRounding = 14; st.FrameRounding = 9;
  st.WindowBorderSize = 1.5f; st.FrameBorderSize = 0.f;
  ImVec4 *c = st.Colors;
  c[ImGuiCol_Text]          = ImVec4(0.93f, 0.94f, 0.97f, 1.f);
  c[ImGuiCol_TextDisabled]  = ImVec4(0.50f, 0.52f, 0.62f, 1.f);
  c[ImGuiCol_WindowBg]      = ImVec4(0.040f, 0.045f, 0.070f, 0.96f);
  c[ImGuiCol_Border]        = ImVec4(0.98f, 0.46f, 0.12f, 0.55f);
  c[ImGuiCol_Button]        = ImVec4(0.12f, 0.13f, 0.20f, 1.f);
  c[ImGuiCol_ButtonHovered] = ImVec4(0.18f, 0.20f, 0.30f, 1.f);
  c[ImGuiCol_ButtonActive]  = ImVec4(0.98f, 0.46f, 0.12f, 1.f);
  float scale = g_dispH / 540.f; if (scale < 1.f) scale = 1.f;
  st.ScaleAllSizes(scale);
  io.FontGlobalScale = scale;
  ImGui_ImplOpenGL3_Init("#version 300 es");
  clock_gettime(CLOCK_MONOTONIC, &g_last);
  g_imguiUp = true;
}

static long long ms_now() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000; }

// Closed: nothing on screen (a double tap in the right-side zone opens the bar; with PB_SHOW_BUTTON a small PLAYS button is shown too).
// Open: a compact panel (see pb_bar): header row + grid of square boxes, 4 x 3 visible, scrolls up / down; choosing a play hides it again.
// The newest status line floats under the bar for a few seconds after something happens.
static void draw_ui(int W, int H) {
  ImGuiIO &io = ImGui::GetIO();
  const ImGuiStyle &sty = ImGui::GetStyle();
  const float sc = io.FontGlobalScale;

  static char lastMsg[96] = "";
  static long long msgAt = 0;
  const char *m = pb_msg();
  if (strcmp(m, lastMsg) != 0) { snprintf(lastMsg, sizeof lastMsg, "%s", m); msgAt = ms_now(); }
  const bool toast = m[0] && ms_now() - msgAt < 6000;

  float barW = 0.f, barH = 0.f; pb_panel_size((float)W, (float)H, barW, barH);
  auto drawPill = [&](const char *text, float tx, float ty) {   // small dark pill with text, drawn over everything, not touchable
    ImDrawList *fg = ImGui::GetForegroundDrawList();
    ImFont *font = ImGui::GetFont();
    const float fs = ImGui::GetFontSize() * 0.95f, pad = 8.f * sc;
    const ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0.f, text);
    fg->AddRectFilled(ImVec2(tx, ty), ImVec2(tx + ts.x + 2.f * pad, ty + ts.y + pad), IM_COL32(0, 0, 0, 170), 8.f * sc);
    fg->AddText(font, fs, ImVec2(tx + pad, ty + pad * 0.5f), IM_COL32(255, 255, 255, 240), text);
  };

  static bool everOpened = false;
  static long long hintUntil = 0;
  if (g_open) everOpened = true;
  if (!hintUntil) hintUntil = ms_now() + 12000;

  if (!g_open && !PB_SHOW_BUTTON) {                    // closed: no window at all, so no touch is ever taken from the game
    pb_touch();                                        // keep the play list loading in the background
    pthread_mutex_lock(&g_inmu);
    g_rw = g_rh = 0.f;
    pthread_mutex_unlock(&g_inmu);
    if (!everOpened && ms_now() < hintUntil) {         // first seconds only: show where the gesture works
      ImDrawList *fg = ImGui::GetForegroundDrawList();
      const ImVec2 a(g_dt.zx0 * W, g_dt.zy0 * H), b(g_dt.zx1 * W, g_dt.zy1 * H);
      fg->AddRectFilled(a, b, IM_COL32(255, 255, 255, 14), 12.f * sc);
      fg->AddRect(a, b, IM_COL32(255, 255, 255, 80), 12.f * sc, 0, 1.2f * sc);
      for (int i = 0; i < g_dt.nblk; i++) {            // the controller spots that never count
        const ImVec2 ba(g_dt.blk[i].x0 * W, g_dt.blk[i].y0 * H), bb(g_dt.blk[i].x1 * W, g_dt.blk[i].y1 * H);
        fg->AddRectFilled(ba, bb, IM_COL32(220, 40, 40, 46), 8.f * sc);
        fg->AddRect(ba, bb, IM_COL32(220, 60, 60, 120), 8.f * sc, 0, 1.2f * sc);
      }
      const char *t = "Double-tap anywhere on this side";   // the zone is drawn on the right side (gesture.h)
      const ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(ImGui::GetFontSize() * 0.95f, FLT_MAX, 0.f, t);
      drawPill(t, (a.x + b.x) * 0.5f - ts.x * 0.5f - 8.f * sc, (a.y + b.y) * 0.5f - ts.y * 0.5f);
    } else if (toast) {
      drawPill(m, g_px * W, g_py * H);
    }
    return;
  }
  if (g_open) {                                        // keep the whole bar on screen
    const float maxX = 1.f - barW / W, maxY = 1.f - barH / H;
    if (g_px > maxX) g_px = maxX;
    if (g_py > maxY) g_py = maxY;
  }
  ImGui::SetNextWindowPos(ImVec2(g_px * W, g_py * H), ImGuiCond_Always);
  int flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
              ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
              ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoBackground;
  if (g_open) ImGui::SetNextWindowSize(ImVec2(barW, barH), ImGuiCond_Always);
  else flags |= ImGuiWindowFlags_AlwaysAutoResize;
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, g_open ? ImVec2(0.f, 0.f) : ImVec2(sty.WindowPadding.x * 0.35f, sty.WindowPadding.y * 0.35f));
  ImGui::Begin("##playbook", nullptr, flags);
  ImGui::PopStyleVar(2);

  if (!g_open) {
    pb_touch();                                        // keep the play list loading while closed
    static float dragAcc = 0.f;                        // how far this press moved: a tap opens, a drag moves
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.f, 0.f, 0.f, 0.60f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.f, 0.f, 0.f, 0.60f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(1.f, 1.f, 1.f, 0.28f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.f, 1.f, 1.f, 0.38f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.2f * sc);
    const bool clicked = ImGui::Button(" PLAYS ##pbopen");
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(4);
    if (ImGui::IsItemActivated()) dragAcc = 0.f;
    if (ImGui::IsItemActive()) {
      dragAcc += fabsf(io.MouseDelta.x) + fabsf(io.MouseDelta.y);
      g_px += io.MouseDelta.x / W; g_py += io.MouseDelta.y / H;
      g_px = g_px < 0.f ? 0.f : (g_px > 0.95f ? 0.95f : g_px);
      g_py = g_py < 0.f ? 0.f : (g_py > 0.90f ? 0.90f : g_py);
    }
    if (clicked && dragAcc < 10.f * sc) g_open = true;
  } else {
    bool closeMenu = false; float ddx = 0.f, ddy = 0.f;
    pb_bar(barW, barH, sc, closeMenu, ddx, ddy);
    g_px += ddx / W; g_py += ddy / H;                  // the grip on the left moves the bar
    g_px = g_px < 0.f ? 0.f : (g_px > 1.f - barW / W ? 1.f - barW / W : g_px);
    g_py = g_py < 0.f ? 0.f : (g_py > 1.f - barH / H ? 1.f - barH / H : g_py);
    if (closeMenu) g_open = false;
  }
  ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
  pthread_mutex_lock(&g_inmu);
  g_rx = wp.x; g_ry = wp.y; g_rw = ws.x; g_rh = ws.y;  // only the bar / button takes touches; everything else reaches the game
  pthread_mutex_unlock(&g_inmu);
  ImGui::End();

  if (toast) drawPill(m, wp.x, wp.y + ws.y + 6.f * sc);
}

// ---------------------------------------------------------------- per-frame work (runs inside eglSwapBuffers)
static void frame(EGLDisplay d, EGLSurface s) {
  EGLContext ctx = eglGetCurrentContext();
  if (ctx == EGL_NO_CONTEXT || eglGetCurrentSurface(EGL_DRAW) != s) return;
  EGLint w = 0, h = 0;
  eglQuerySurface(d, s, EGL_WIDTH, &w);
  eglQuerySurface(d, s, EGL_HEIGHT, &h);
  if (w < 320 || h < 180) return;                      // helper / tiny surfaces
  if (g_dispW <= 0) { g_dispW = w; g_dispH = h; }      // fallback when the system could not tell: the first big surface
  if (ctx != g_ctx) {                                  // first frame, or the GL context was recreated
    if (g_imguiUp) { ImGui::DestroyContext(); g_imguiUp = false; }
    g_ctx = ctx;
    logf_("context %p surface %dx%d screen %dx%d", ctx, w, h, g_dispW, g_dispH);
    imgui_up();
  }
  ImGuiIO &io = ImGui::GetIO();
  io.DisplaySize = ImVec2((float)g_dispW, (float)g_dispH);                       // layout + touches in screen pixels
  io.DisplayFramebufferScale = ImVec2((float)w / (float)g_dispW, (float)h / (float)g_dispH);   // drawing in buffer pixels
  timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
  float dt = (now.tv_sec - g_last.tv_sec) + (now.tv_nsec - g_last.tv_nsec) * 1e-9f;
  g_last = now; io.DeltaTime = dt > 0.f ? dt : 1.f / 60.f;

  std::vector<TouchEv> evs;
  pthread_mutex_lock(&g_inmu); evs.swap(g_evs); pthread_mutex_unlock(&g_inmu);
  for (auto &e : evs) { if (e.kind == 0) io.AddMousePosEvent(e.x, e.y); else io.AddMouseButtonEvent(0, e.down); }

  GLint fbDraw = 0, fbRead = 0;                        // the ImGui backend restores everything except the framebuffer bindings
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fbDraw);
  glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &fbRead);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  ImGui_ImplOpenGL3_NewFrame();
  ImGui::NewFrame();
  draw_ui(g_dispW, g_dispH);
  ImGui::Render();
  ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)fbDraw);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)fbRead);
}

static EGLBoolean (*orig_swap)(EGLDisplay, EGLSurface) = nullptr;
static thread_local bool tl_in = false;
static EGLBoolean hk_swap(EGLDisplay d, EGLSurface s) {
  if (!tl_in) { tl_in = true; frame(d, s); tl_in = false; }
  return orig_swap(d, s);
}

// ---------------------------------------------------------------- GOT patching (the game library's import slots)
struct DlCtx { const char *name; uintptr_t base; const ElfW(Phdr) *phdr; int phnum; };
static int dl_cb(struct dl_phdr_info *info, size_t, void *data) {
  DlCtx *c = (DlCtx *)data;
  if (info->dlpi_name && strstr(info->dlpi_name, c->name)) {
    c->base = info->dlpi_addr; c->phdr = info->dlpi_phdr; c->phnum = info->dlpi_phnum; return 1;
  }
  return 0;
}

static int patch_got(const char *lib, const char *sym, void *hook, void **origOut) {
  DlCtx c = {lib, 0, nullptr, 0};
  if (!dl_iterate_phdr(dl_cb, &c)) return 0;
  const ElfW(Dyn) *dyn = nullptr;
  for (int i = 0; i < c.phnum; i++)
    if (c.phdr[i].p_type == PT_DYNAMIC) dyn = (const ElfW(Dyn) *)(c.base + c.phdr[i].p_vaddr);
  if (!dyn) return 0;
  auto fix = [&](uintptr_t p) { return p >= c.base ? p : c.base + p; };

  uintptr_t jmprel = 0, rela = 0, symtab = 0, strtab = 0; size_t jmpsz = 0, relasz = 0;
  for (const ElfW(Dyn) *d = dyn; d->d_tag != DT_NULL; d++) {
    switch (d->d_tag) {
      case DT_JMPREL:   jmprel = fix(d->d_un.d_ptr); break;
      case DT_PLTRELSZ: jmpsz = d->d_un.d_val; break;
      case DT_RELA:     rela = fix(d->d_un.d_ptr); break;
      case DT_RELASZ:   relasz = d->d_un.d_val; break;
      case DT_SYMTAB:   symtab = fix(d->d_un.d_ptr); break;
      case DT_STRTAB:   strtab = fix(d->d_un.d_ptr); break;
    }
  }
  if (!symtab || !strtab) return 0;

  const long pg = sysconf(_SC_PAGESIZE);
  int patched = 0;
  struct Tbl { uintptr_t p; size_t sz; } tbls[2] = {{jmprel, jmpsz}, {rela, relasz}};
  for (auto &t : tbls) {
    if (!t.p) continue;
    const ElfW(Rela) *r = (const ElfW(Rela) *)t.p;
    for (size_t i = 0; i < t.sz / sizeof(ElfW(Rela)); i++) {
      unsigned type = (unsigned)(r[i].r_info & 0xffffffffu);
      unsigned si = (unsigned)(r[i].r_info >> 32);
      if (type != 1026 && type != 1025) continue;           // R_AARCH64_JUMP_SLOT, R_AARCH64_GLOB_DAT
      const ElfW(Sym) *sy = &((const ElfW(Sym) *)symtab)[si];
      if (strcmp((const char *)strtab + sy->st_name, sym) != 0) continue;
      void **slot = (void **)(c.base + r[i].r_offset);
      if (*slot == hook) continue;
      if (mprotect((void *)((uintptr_t)slot & ~(uintptr_t)(pg - 1)), pg, PROT_READ | PROT_WRITE) != 0) {
        logf_("mprotect failed for %s slot", sym); continue;
      }
      if (!*origOut) *origOut = *slot;                      // keep whatever is there (maybe another mod's hook): we chain to it
      __atomic_store_n(slot, hook, __ATOMIC_RELEASE);
      patched++;
    }
  }
  return patched;
}

// ---------------------------------------------------------------- start-up
static int collect_cb(struct dl_phdr_info *info, size_t, void *data) {
  if (info->dlpi_name && info->dlpi_name[0]) ((std::vector<std::string> *)data)->push_back(info->dlpi_name);
  return 0;
}
// the game library = the loaded library that exports the game's own play-call function (works for any repack / file name)
static bool is_system_path(const std::string &n) {          // the game lib is never a system / vendor lib
  static const char *P[] = {"/system/", "/system_ext/", "/apex/", "/vendor/", "/product/", "/odm/", "/linkerconfig/", "[vdso]"};
  for (const char *p : P) if (n.compare(0, strlen(p), p) == 0) return true;
  return n.find('/') == std::string::npos;                  // bare names are system libs the loader preloaded
}
static std::string find_game_lib() {
  static std::set<std::string> asked;                       // v1.6: every lib is asked once; a loaded lib's exports never change
  std::vector<std::string> names;
  dl_iterate_phdr(collect_cb, &names);                      // collect first, dlopen outside the loader's iteration
  for (const std::string &n : names) {
    if (n.find("libplaybook") != std::string::npos || is_system_path(n) || asked.count(n)) continue;
    void *h = dlopen(n.c_str(), RTLD_NOW | RTLD_NOLOAD);
    if (!h) continue;                                       // not ready yet: asked again next round
    const bool ok = dlsym(h, "_Z27CCH_SetupTeamDefenseNoDelayv") != nullptr;
    dlclose(h);
    if (ok) return n;
    asked.insert(n);
  }
  return "";
}

static void *installer(void *) {
  std::string game;
  for (int i = 0; i < 3000 && game.empty(); i++) {          // wait up to ~3 minutes for the game library
    game = find_game_lib();
    if (game.empty()) usleep(60 * 1000);
  }
  if (game.empty()) { logf_("game library not found - nothing hooked"); return nullptr; }
  logf_("game library: %s", game.c_str());
  const char *base = strrchr(game.c_str(), '/');
  base = base ? base + 1 : game.c_str();

  for (int t = 0; t < 20 && !g_dispFromJni; t++) {          // screen size, the space touches are in
    int W = 0, H = 0;
    if (jni_display_size(W, H)) { g_dispW = W; g_dispH = H; g_dispFromJni = true; logf_("screen size %dx%d", W, H); }
    else usleep(250 * 1000);
  }
  if (!g_dispFromJni) logf_("screen size unknown - the first big surface is used");

  const int gotSwap  = patch_got(base, "eglSwapBuffers", (void *)hk_swap, (void **)&orig_swap);
  const int gotInput = patch_got(base, "AInputQueue_getEvent", (void *)hk_getEvent, (void **)&orig_getEvent);
  logf_("GOT hooks: swap slots=%d, input slots=%d", gotSwap, gotInput);
  if (!gotSwap) logf_("no eglSwapBuffers slot in the game library - the panel can not be drawn");

  pb_init(game.c_str(), [](const char *s) { logf_("%s", s); });
  return nullptr;
}

__attribute__((constructor)) static void playbook_init() {
  logf_("libplaybook v1.10 loaded");
  load_cfg();
  pthread_t th;
  pthread_create(&th, nullptr, installer, nullptr);
  pthread_detach(th);
}
