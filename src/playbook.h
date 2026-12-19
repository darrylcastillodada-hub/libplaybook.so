// playbook.h - Angkol 2k PLAY tab: call the game's own offensive plays and defensive sets (offline single-player)
#pragma once

// Call once, after the game library is loaded (from the installer thread). gameLib = the game library's file name,
// logfn = line logger (the project's logf_ wrapper) or nullptr for logcat only.
// Resolves the game's play-call functions by symbol and hooks the coach tick + the AI defense-set pickers.
void pb_init(const char *gameLib, void (*logfn)(const char *));

// Size of the play panel in screen pixels for a W x H screen (v1.8: a header row and a grid of square boxes).
void pb_panel_size(float W, float H, float &w, float &h);

// Where the user's picked plays are saved (one small text file). Call before the panel is first drawn.
void pb_set_store_path(const char *path);
// true = picking plays is allowed any time (cfg `editany=1`); default: only while the game is paused or in a timeout.
void pb_set_edit_any(bool on);

// Draws the play panel into the current window (borderless, no background, size w x h from pb_panel_size; sc = UI scale).
// v1.10: the panel shows only the user's four picked offense / defense plays (one row of square boxes). EDIT (paused / timeout only)
// shows every play as boxes, 4 columns x 3 rows, scrolling up / down, to pick the four. OFFENSE and DEFENSE are separate tabs.
// closeMenu is set when the user picked an entry or pressed X. dragDX/dragDY = how far the grip was dragged this frame.
void pb_bar(float w, float h, float sc, bool &closeMenu, float &dragDX, float &dragDY);

// Call every frame while the list is closed, so the play list keeps loading in the background.
void pb_touch();

// Give the AI its own defense back (also available as the last row of the DEFENSE list).
void pb_release_def();

// Short status text for the bottom line of the panel (valid until the next call).
const char *pb_msg();
