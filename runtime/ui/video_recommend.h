// The window with the video settings recommended for this PC (runtime/settings.c VideoRec) next to the player's own, and
// the words it has for them. Opened by the first PLAY with an older settings file (launcher.mm) and by F1 > Display's
// first row, in the game and on the start screen (menu.mm).
#pragma once
#include <string>
extern "C" {
#include "settings.h"
}

std::string video_up_text(int up, int share, bool full = false);  // "DLSS Performance"; full: "NVIDIA DLSS"
std::string video_fps_text(int fps);                              // "60 FPS"
// The 3D picture's height that a fixed Resolution stands for (output_scale.c); 0: it goes by the display's
int video_size_lines(int size, bool whole);
#ifndef __APPLE__
bool video_dlss_runs(bool in_game);  // DLSS runs, or on the start screen: will with the game, as far as is known
#endif
// Nothing is drawn smaller to be rebuilt: the whole size, where an older file's 3x and 4x end at 200% (Native AA too)
bool video_drawn_whole(int up, int share);

#define VIDEO_WINDOW "##videorec"  // (ImGui::OpenPopup)
enum { VIDEO_OPEN = -1, VIDEO_KEPT = 0, VIDEO_USED = 1, VIDEO_CLOSED = 2 };  // (still open; closed by B / Esc: no answer)
// Draws it, and does what was chosen: into g_settings at once, and saved. s: pixels per unit of its layout, font: the
// text's scale. asked: the question before PLAY, which wants an answer
int video_window(float s, float font, bool asked, bool in_game);
