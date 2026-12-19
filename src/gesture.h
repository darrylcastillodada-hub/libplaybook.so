// gesture.h - double-tap detector used to open / close the play bar.
// Pure logic (no Android, no ImGui) so it can be tested on a PC. It is fed every touch that is NOT for the bar and never
// swallows anything: the game still receives all of those touches.
// v1.6: the zone is the LEFT side of the screen, next to the movement stick (it used to be the top centre).
#pragma once
#include <math.h>

struct DoubleTap {
  // where the gesture counts, as fractions of the screen: the left side, from a little below the top down to the bottom edge, so it covers
  // the movement stick and the court next to it. The right side (shoot / pass buttons) and the centre never count.
  float zx0 = 0.00f, zx1 = 0.34f, zy0 = 0.28f, zy1 = 1.00f;
  long long tapMs = 280;        // a tap: finger down for at most this long
  long long gapMs = 380;        // the second tap must start within this long after the first one ended
  float slopFrac = 0.040f;      // finger movement allowed inside one tap, as a fraction of the screen height
  float nearFrac = 0.110f;      // the two taps must land this close together (fraction of the screen height)

  bool pressing = false; float px = 0, py = 0; long long pt = 0;      // the press being watched
  bool haveTap = false;  float tx = 0, ty = 0; long long tt = 0;      // the first tap of a possible pair

  bool inZone(float x, float y, float W, float H) const { return x >= zx0 * W && x <= zx1 * W && y >= zy0 * H && y <= zy1 * H; }
  void reset() { pressing = false; haveTap = false; }

  // action = AMOTION_EVENT_ACTION_* (masked): 0 down, 1 up, 2 move, 3 cancel, 5/6 another finger down/up.
  // ms = event time in milliseconds. Returns true on the event that completes a double tap.
  bool feed(int action, float x, float y, long long ms, float W, float H) {
    const float slop = slopFrac * H, nearD = nearFrac * H;
    switch (action) {
      case 0:                                                        // first finger down
        if (haveTap && ms - tt > gapMs) haveTap = false;
        pressing = inZone(x, y, W, H);
        if (!pressing) haveTap = false;                              // a touch elsewhere breaks the pair
        px = x; py = y; pt = ms;
        return false;
      case 2:                                                        // moved too far: a swipe, not a tap
        if (pressing && hypotf(x - px, y - py) > slop) { pressing = false; haveTap = false; }
        return false;
      case 3: case 5: case 6:                                        // cancel / second finger: start over
        pressing = false; haveTap = false;
        return false;
      case 1: {                                                      // finger up
        if (!pressing) return false;
        pressing = false;
        if (ms - pt > tapMs || hypotf(x - px, y - py) > slop) { haveTap = false; return false; }   // too slow or dragged
        if (haveTap && ms - tt <= gapMs && hypotf(px - tx, py - ty) <= nearD) { haveTap = false; return true; }
        haveTap = true; tx = px; ty = py; tt = ms;
        return false;
      }
    }
    return false;
  }
};
