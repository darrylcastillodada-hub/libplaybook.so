# playbook - standalone PLAY overlay (libplaybook.so) v1.10

Call the game's own offensive plays and defensive sets from a slim bar. Offline single-player only.
It is a separate library: it does not need libdisplayfx and does not change it.

## Using it
- **Open / close the bar: double tap anywhere on the RIGHT side of the screen** (right half, 50-100% of the width, 6-100% of the height)
  except the controller spots: the shoot / pass / defense button cluster (x 60-100%, y 40-100%) and the pause / menu corner (x 86-100%, y 0-16%).
  Double-tapping a controller never opens the bar; a touch on a blocked spot between the two taps also cancels the pair.
  It follows each finger by its id, so a double tap with the right thumb works while the left thumb holds the movement stick.
  The touches are not swallowed: the game still gets them. For the first 12 seconds a faint box shows where the zone is.
- Different button layout? In `Android/data/<package>/files/2kplaybook.cfg` put a line `zone=x0,y0,x1,y1` (fractions of the screen from the top left,
  e.g. `zone=0.50,0.06,1.00,1.00`) and one `block=x0,y0,x1,y1` line per controller spot (up to 8, e.g. `block=0.60,0.40,1.00,1.00`).
  `block=` lines in the file replace the built-in blocked spots. The log shows what is in use (`gesture zone: ...`, `gesture block ...`).
  For the first 12 seconds a faint box shows the zone and the blocked spots in red.
- While one finger holds the stick, the panel itself only takes taps once that finger is lifted (the game needs to see the stick finger's touches).
- The panel (v1.10): a header row `[grip] [OFFENSE] [DEFENSE] [TEAM] [EDIT] [X]` and under it **one row of four square boxes: your four picked plays**
  (on the defense tab a `RELEASE DEFENSE` strip sits under the row). It opens on the right side, near the thumb. Drag the grip to move it.
  Tap a box to call that play; the panel closes again. Long names wrap onto 2-3 lines inside the box.
- **Picking your four plays**: tap `EDIT` (only while the game is **paused or in a timeout**; otherwise the button is dim and says so).
  The panel then shows every play as square boxes (4 across, 3 rows, drag up / down for more) for the tab you are on. Tap a box to pick it
  (orange, numbered 1-4), tap again to drop it. A 5th pick replaces the oldest one. `DONE n/4` leaves edit mode. If the game resumes
  while you are editing, edit mode closes by itself. Picks are saved in `Android/data/<package>/files/2kplaybook.fav` and are there next time.
  Until you pick, offense shows the four quick plays and defense shows MAN-TO-MAN, 2-3 ZONE, HALF PRESS, FULL PRESS.
  Offense picks are remembered by play name: a pick that is not in the current team's playbook shows greyed out.
- Edit gate: allowed when `Game_IsPaused()` is true, or the coach tick has been idle for 0.6 s (it idles in pauses and timeouts). If your timeout is not
  detected, put a line `editany=1` in `2kplaybook.cfg` to allow picking any time. The log line `[PB] edit plays: paused=.. idleMs=..` shows what the gate saw.
- **OFFENSE**: the first row is the 4 quick plays (pick and roll, isolation, post up, default), then the team's playbook with its real play names.
  A play starts on the next live ball / inbound. The bar reports `accepted` or `game did not set it up`.
- **DEFENSE**: man, 2-3 / 3-2 / 1-3-1 zone, half / full press, half / full trap. The set stays until you pick another one or press `RELEASE DEFENSE`.
- `TEAM AUTO / HOME / AWAY`: switch the controlled side if the automatic detection picks the wrong one.
- Optional: build with `-DPB_SHOW_BUTTON=1` to also keep a small PLAYS button on screen while the bar is closed.

## How it works
- Finds the game library by its own exported play-call function (any file name / repack). System libs are skipped and every lib is asked only once.
- Patches the game library's import slots (GOT) for `eglSwapBuffers` and `AInputQueue_getEvent` only - the same slots other mods patch, so the hooks chain.
- Inline hooks (And64) on the game's coach tick `CCH_UpdateCoaches` and the three AI defense pickers `Def_Call{Fullcourt,Halfcourt,Transition}Set`.
- Queued requests run on the coach tick, never from the UI thread.
- Light on the game thread (v1.6): the controlled side is looked up every 20 ticks (always fresh while a request is pending), the play list is rebuilt
  only when it is empty, every ~240 ticks while the bar is open and every ~1800 ticks while it is closed.
- The bar is laid out in screen pixels (size from the system), so touches still hit it when another mod renders the game at a lower resolution.
- Game data it reads: the ball holder's position (`AI_PLAYER + 2952`) and the offense / defense team (`gRef_Data + 0x50 / 0x58`). They match the current
  game lib; another game build needs them checked again.

## Build
Push to GitHub -> Actions -> `Build libplaybook.so` -> artifacts:
- `libplaybook-arm64-v8a` : the library
- `carrier-playbook-only` : `libc++_shared.so` (needs libplaybook.so) + `libplaybook.so`
- `carrier-displayfx-and-playbook` : `libc++_shared.so` (needs libdisplayfx.so AND libplaybook.so) + `libplaybook.so`

The build fails if the lib depends on anything but system libs.

## Install (MT Manager), no smali needed
Put the files in `lib/arm64-v8a/` of the APK, then re-sign and install.
- Playbook alone: copy both files of `carrier-playbook-only` (replace `libc++_shared.so`).
- Together with displayfx: copy both files of `carrier-displayfx-and-playbook` **and** `libdisplayfx.so` from the displayfx build (replace `libc++_shared.so`).
  Only one `libc++_shared.so` can exist, so use this carrier instead of displayfx's own.
- The carriers are the NDK's `libc++_shared.so`. If an APK's own copy is a different NDK version and the game does not start, put the APK's original file back and patch
  it instead: `patchelf --add-needed libplaybook.so lib/arm64-v8a/libc++_shared.so`.

(Smali alternative: `System.loadLibrary("playbook")` next to the existing loadLibrary line.)

## Log
`Android/data/<package>/files/2kplaybook.log`: `libplaybook v1.7 loaded`, `gesture zone: ...`, `game library: ...`, `GOT hooks: ...`, `[PB] symbols: ...`, `[PB] hook ...`,
`[PB] play names ...`, and one `[PB] offense ...` / `[PB] defense ...` / `[PB] verify ...` line per call.
If the bar says `PLAY not available - see the log`, the `[PB]` lines say which game function is missing.

## Changes
- **v1.10**: the panel shows only your four picked offense and four picked defense plays (one row of boxes); `EDIT` (paused / timeout only) lets you pick them from the full list; picks are saved in `2kplaybook.fav`; cfg `editany=1`.
- **v1.9**: the long one-line bar is now a compact panel: header row + grid of square boxes (4 x 3 visible, scrolls up / down) so every box is easy to reach with the thumb.
- **v1.8**: the double-tap zone is now the whole right half minus the controller spots (`block=` rectangles); hint box shows the blocked spots in red.
- **v1.7**: the double-tap zone moved to the right side, above the buttons (the old left zone is gone); the detector follows each finger, so it works with the
  other thumb on the stick; optional `zone=` line in `2kplaybook.cfg`.
- **v1.6**: the double-tap zone moved from the top centre to the left side next to the stick; lighter background work (side lookup, list rebuild,
  game-lib search); typo in the `Game_IsGamePaused` fallback name fixed; unused zlib dependency removed; README rewritten; duplicate `src/.github` removed.
- v1.5: real play names from the game's text table, accept / not-set-up check after a call, double-tap bar.
