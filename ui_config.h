#pragma once
#include <string>

struct Rgba {
    double r = 0, g = 0, b = 0, a = 1.0;
};

struct Palette {
    Rgba bg, surface, surface2, text, muted, accent, accent2, border;
};

// GUI appearance, stored in the single config file
// ~/.config/mozart/config alongside playback settings. Colours come
// from the one built-in palette, overridable per-key in the same file
// (bg, surface, surface2, text, muted, accent, accent2, border as
// #RRGGBB). Window opacity is left to the compositor (window rules).
struct UiConfig {
    std::string layout = "clean";          // clean|sidebar|top|focus|compact
    // Colour overrides from the config file (empty = built-in default).
    std::string bg, surface, surface2, text, muted, accent, accent2, border;
    double font_scale = 1.0;               // 0.7 .. 2.5 (accessibility zoom)
    int corner_radius = 0;                 // px at scale 1; 0 = sharp edges
    bool show_art = true;
    bool show_visualizer = true;
    bool rounded_art = false;

    Palette palette() const;
    void cycleLayout(int dir);
};

UiConfig loadUiConfig();
void saveUiConfig(const UiConfig& cfg);
Rgba parseHexColor(const std::string& hex, const Rgba& fallback);
