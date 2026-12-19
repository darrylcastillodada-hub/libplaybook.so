# playbook - standalone PLAY overlay (libplaybook.so) v1.7

Call the game's own offensive plays and defensive sets from a slim bar. Offline single-player only.
It is a separate library: it does not need libdisplayfx and does not change it.

## Using it
- **Open / close the bar: double tap on the RIGHT side of the screen**, in the free band above the shoot / pass / defense buttons
  (right 60-94% of the width, 15-38% of the height). The buttons live lower, so double-tapping a controller never opens the bar;
  a touch on anything outside the zone between the two taps also cancels the pair.
  It follows each finger by its id, so a double tap with the right thumb works while the left thumb holds the movement stick.
  The touches are not swallowed: the game still gets them. For the first 12 seconds a faint box shows where the zone is.
- Different button layout? Put a line `zone=x0,y0,x1,y1` (fractions of the screen from the top left, e.g. `zone=0.60,0.15,0.94,0.38`) in
  `Android/data/<package>/files/2kplaybook.cfg`. The log shows the zone in use (`gesture zone: ...`).
- While one finger holds the stick, the bar itself only takes taps once that finger is lifted (the game needs to see the stick finger's touches).
- The bar: `[grip] [OFFENSE | DEFENSE] [four chips, drag left / right for more] [TEAM: AUTO/HOME/AWAY] [X]`.
  Drag the grip on the left to move the bar. Picking an entry (or X) closes the bar again.
- **OFFENSE**: 4 quick plays (pick and roll, isolation, post up, default) and then the team's playbook with its real play names.
  A play starts on the next live ball / inbound. The bar reports `accepted` or `game did not set it up`.
- **DEFENSE**: man, 2-3 / 3-2 / 1-3-1 zone, half / full press, half / full trap. The set stays until you pick another one or press `RELEASE DEFENSE`.
- `TEAM: AUTO / HOME / AWAY`: switch the controlled side if the automatic detection picks the wrong one.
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
- **v1.7**: the double-tap zone moved to the right side, above the buttons (the old left zone is gone); the detector follows each finger, so it works with the
  other thumb on the stick; optional `zone=` line in `2kplaybook.cfg`.
- **v1.6**: the double-tap zone moved from the top centre to the left side next to the stick; lighter background work (side lookup, list rebuild,
  game-lib search); typo in the `Game_IsGamePaused` fallback name fixed; unused zlib dependency removed; README rewritten; duplicate `src/.github` removed.
- v1.5: real play names from the game's text table, accept / not-set-up check after a call, double-tap bar.
