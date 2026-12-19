// playbook.h - Angkol 2k PLAY tab: call the game's own offensive plays and defensive sets (offline single-player)
#pragma once

// Call once, after the game library is loaded (from the installer thread). gameLib = the game library's file name,
// logfn = line logger (the project's logf_ wrapper) or nullptr for logcat only.
// Resolves the game's play-call functions by symbol and hooks the coach tick + the AI defense-set pickers.
void pb_init(const char *gameLib, void (*logfn)(const char *));

// Draws the one-line play bar into the current window (borderless, no background, size w x h; sc = UI scale).
// Shows four plays at a time; the rest scroll left/right with a finger. OFFENSE and DEFENSE are separate tabs.
// closeMenu is set when the user picked an entry or pressed X. dragDX/dragDY = how far the grip was dragged this frame.
void pb_bar(float w, float h, float sc, bool &closeMenu, float &dragDX, float &dragDY);

// Call every frame while the list is closed, so the play list keeps loading in the background.
void pb_touch();

// Give the AI its own defense back (also available as the last row of the DEFENSE list).
void pb_release_def();

// Short status text for the bottom line of the panel (valid until the next call).
const char *pb_msg();
