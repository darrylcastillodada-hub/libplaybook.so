# playbook - standalone PLAY overlay (libplaybook.so)

Call the game's own offensive plays and defensive sets from a small panel. Offline single-player only.
It is a separate library: it does not need libdisplayfx and does not change it.

## What it does
- Panel: `[PB] [PLAY]` (drag `[PB]` to move, tap `PLAY` to open). Default place: top right.
- OFFENSE: 4 quick plays + up to 12 plays of the team's playbook (shown as `PLAY xxxx`, real names are a later step).
  A play starts on the next live ball / inbound.
- DEFENSE: man, 2-3 / 3-2 / 1-3-1 zone, half / full press, half / full trap. It stays until you pick another one or press `Release defense`.
- `Team: Auto / Home / Away`: switch the controlled side if the automatic detection picks the wrong one.

## How it works
- Finds the game library by its own exported play-call functions (any file name / repack).
- Patches the game library's import slots (GOT) for `eglSwapBuffers` and `AInputQueue_getEvent` only - the same slots other mods patch, so the hooks chain. No inline hook on libEGL.
- Queued requests run on the game's coach tick (`CCH_UpdateCoaches`), never from the UI thread.
- The panel is laid out in screen pixels (size from the system), so touches still hit it when another mod renders the game at a lower resolution.

## Build
Push to GitHub -> Actions -> `Build libplaybook.so` -> artifacts:
- `libplaybook-arm64-v8a` : the library
- `carrier-playbook-only` : `libc++_shared.so` (needs libplaybook.so) + `libplaybook.so`
- `carrier-displayfx-and-playbook` : `libc++_shared.so` (needs libdisplayfx.so AND libplaybook.so) + `libplaybook.so`

## Install (MT Manager), no smali needed
Put the files in `lib/arm64-v8a/` of the APK, then re-sign and install.
- Playbook alone: copy both files of `carrier-playbook-only` (replace `libc++_shared.so`).
- Together with displayfx: copy both files of `carrier-displayfx-and-playbook` **and** `libdisplayfx.so` from the displayfx build (replace `libc++_shared.so`).
  Only one `libc++_shared.so` can exist, so use this carrier instead of displayfx's own.

(Smali alternative: `System.loadLibrary("playbook")` next to the existing loadLibrary line.)

## Log
`Android/data/<package>/files/2kplaybook.log`: lines `game library: ...`, `GOT hooks: ...`, `[PB] symbols: ...`, `[PB] hook ...`,
and one `[PB] offense ...` / `[PB] defense ...` line per call. If the panel says PLAY is not available, the lines starting with `[PB]` say which game function is missing.
