#pragma once
#include "ui_config.h"
#include <atomic>
#include <functional>
#include <set>
#include <string>
#include <vector>

class Player;

// Runs the native Wayland (xdg-shell toplevel) front-end until the user
// closes the window / presses q / a quit signal arrives.
// Returns 0 on a clean exit, -1 if Wayland is unavailable (caller should
// fall back to the TUI).
// Offline render test: draws one GUI frame to a PNG file (960x620) using
// the real draw code and exits. Used for visual QA of layouts/themes.
int runScreenshotTest(Player& player,
                      std::vector<std::string>& files,
                      std::set<std::string>& starred,
                      int& volume, bool& shuffle, int& repeat,
                      bool& showStarredOnly,
                      UiConfig& ui,
                      const char* pngPath);

int runWaylandUI(Player& player,
                 std::vector<std::string>& files,
                 std::set<std::string>& starred,
                 int& volume, bool& shuffle, int& repeat,
                 bool& showStarredOnly,
                 int sel,
                 UiConfig& ui,
                 const std::atomic<bool>& quitSignal,
                 const std::function<void()>& onTick = {});
