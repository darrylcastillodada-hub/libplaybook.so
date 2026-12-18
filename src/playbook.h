// playbook.h - Angkol 2k PLAY tab: call the game's own offensive plays and defensive sets (offline single-player)
#pragma once

// Call once, after the game library is loaded (from the installer thread). gameLib = the game library's file name,
// logfn = line logger (the project's logf_ wrapper) or nullptr for logcat only.
// Resolves the game's play-call functions by symbol and hooks the coach tick + the AI defense-set pickers.
void pb_init(const char *gameLib, void (*logfn)(const char *));

// ImGui body of the PLAY tab (call it inside the tab's child window). aw = available width.
void pb_ui(float aw, bool &dirty);

// Give the AI its own defense back (the bottom-bar button of the PLAY tab).
void pb_release_def();

// Short status text for the bottom line of the panel (valid until the next call).
const char *pb_msg();
