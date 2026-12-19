// gesture.h - double-tap detector used to open / close the play bar.
// Pure logic (no Android, no ImGui) so it can be tested on a PC. It is fed every touch that is NOT for the bar and never
// swallows anything: the game still receives all of those touches.
//
// v1.8: the zone is the whole RIGHT half minus the controller spots (blocks), instead of a small band.
// v1.7: the zone is on the RIGHT side, in the free band ABOVE the shoot / pass / defense buttons (they live in the lower right),
//       and the detector follows each finger by its id, so a double tap with the right thumb still counts while the left thumb
//       holds the movement stick. A touch that starts on anything outside the zone (a button, the stick) breaks a half-finished pair,
//       so double-tapping a controller can never open the bar. Change the zone with a line `zone=x0,y0,x1,y1` in 2kplaybook.cfg.
#pragma once
#include <math.h>

struct DoubleTap {
  // where the gesture counts, as fractions of the screen (x0, x1 from the left; y0, y1 from the top)
  // v1.8: the zone is the whole right side; the spots where the controllers sit are cut out (blocks). Defaults are a guess - tune with
  // `zone=` / `block=` lines in 2kplaybook.cfg.
  float zx0 = 0.50f, zx1 = 1.00f, zy0 = 0.06f, zy1 = 1.00f;
  struct Rect { float x0, y0, x1, y1; };
  static const int MAXB = 8;
  Rect blk[MAXB] = { {0.60f, 0.40f, 1.00f, 1.00f},      // shoot / pass / defense button cluster (lower right)
                     {0.86f, 0.00f, 1.00f, 0.16f} };    // pause / menu icons (top right corner)
  int nblk = 2;
  long long tapMs = 280;        // a tap: finger down for at most this long
  long long gapMs = 380;        // the second tap must start within this long after the first one ended
  float slopFrac = 0.040f;      // finger movement allowed inside one tap, as a fraction of the screen height
  float nearFrac = 0.110f;      // the two taps must land this close together (fraction of the screen height)

  bool pressing = false; int pid = -1; float px = 0, py = 0; long long pt = 0;   // the press being watched (finger id)
  bool haveTap = false;  float tx = 0, ty = 0; long long tt = 0;                 // the first tap of a possible pair

  bool inRect(const Rect &r, float x, float y, float W, float H) const { return x >= r.x0 * W && x <= r.x1 * W && y >= r.y0 * H && y <= r.y1 * H; }
  bool inZone(float x, float y, float W, float H) const {
    if (!(x >= zx0 * W && x <= zx1 * W && y >= zy0 * H && y <= zy1 * H)) return false;
    for (int i = 0; i < nblk; i++) if (inRect(blk[i], x, y, W, H)) return false;     // on a controller: never counts
    return true;
  }
  void reset() { pressing = false; pid = -1; haveTap = false; }

  // a finger went down (the first one, or another one while others are already down). id = the finger's pointer id.
  void down(int id, float x, float y, long long ms, float W, float H) {
    if (haveTap && ms - tt > gapMs) haveTap = false;
    if (pressing) { pressing = false; pid = -1; haveTap = false; return; }   // a second finger in the middle of a tap: start over
    if (inZone(x, y, W, H)) { pressing = true; pid = id; px = x; py = y; pt = ms; return; }
    haveTap = false;                                              // a touch anywhere else (a button, the stick) breaks the pair
  }
  // a finger moved (call it for every finger of a move event)
  void move(int id, float x, float y, float H) {
    if (pressing && id == pid && hypotf(x - px, y - py) > slopFrac * H) { pressing = false; pid = -1; haveTap = false; }   // a swipe, not a tap
  }
  // a finger went up. Returns true on the event that completes a double tap.
  bool up(int id, float x, float y, long long ms, float H) {
    if (!pressing || id != pid) return false;
    pressing = false; pid = -1;
    const float slop = slopFrac * H, nearD = nearFrac * H;
    if (ms - pt > tapMs || hypotf(x - px, y - py) > slop) { haveTap = false; return false; }   // too slow or dragged
    if (haveTap && ms - tt <= gapMs && hypotf(px - tx, py - ty) <= nearD) { haveTap = false; return true; }
    haveTap = true; tx = px; ty = py; tt = ms;
    return false;
  }
  void cancel() { reset(); }                                      // the system cancelled the touch
};
