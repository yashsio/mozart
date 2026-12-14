#include "ui_config.h"
#include "config.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <vector>

namespace fs = std::filesystem;

static std::string cfgBase() {
    const char* x = getenv("XDG_CONFIG_HOME");
    if (x && *x) return std::string(x) + "/mozart";
    const char* h = getenv("HOME");
    return std::string(h ? h : "/tmp") + "/.config/mozart";
}
static std::string uiCfgFile() { return cfgBase() + "/ui"; }
static std::string themeCfgFile() { return cfgBase() + "/theme.conf"; }

Rgba parseHexColor(const std::string& hex, const Rgba& fallback) {
    if (hex.size() < 7 || hex[0] != '#') return fallback;
    auto hv = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return 0;
    };
    auto byte = [&](size_t i) { return (hv(hex[i]) * 16 + hv(hex[i + 1])) / 255.0; };
    Rgba c;
    c.r = byte(1); c.g = byte(3); c.b = byte(5); c.a = 1.0;
    if (hex.size() >= 9) c.a = byte(7);
    return c;
}

// The one built-in theme.
static Palette builtinPalette() {
    Palette p;
    p.bg       = parseHexColor("#0B0E17", {});
    p.surface  = parseHexColor("#151A2A", {});
    p.surface2 = parseHexColor("#1E2638", {});
    p.text     = parseHexColor("#E6EAF2", {});
    p.muted    = parseHexColor("#8A93A8", {});
    p.accent   = parseHexColor("#7C9EFF", {});
    p.accent2  = parseHexColor("#B388FF", {});
    p.border   = parseHexColor("#2A3348", {});
    return p;
}

Palette UiConfig::palette() const {
    Palette pal = builtinPalette();
    auto ov = [](Rgba& field, const std::string& hex) {
        if (!hex.empty()) field = parseHexColor(hex, field);
    };
    ov(pal.bg, bg); ov(pal.surface, surface); ov(pal.surface2, surface2);
    ov(pal.text, text); ov(pal.muted, muted); ov(pal.accent, accent);
    ov(pal.accent2, accent2); ov(pal.border, border);
    return pal;
}

void UiConfig::cycleLayout(int dir) {
    static const std::vector<std::string> layouts = {"clean", "sidebar", "top", "focus", "compact"};
    int idx = 0;
    for (int i = 0; i < (int)layouts.size(); i++)
        if (layouts[i] == layout) idx = i;
    idx = (idx + dir + (int)layouts.size()) % (int)layouts.size();
    layout = layouts[idx];
}

static bool parseBool(const std::string& v, bool dflt) {
    if (v == "true" || v == "1") return true;
    if (v == "false" || v == "0") return false;
    return dflt;
}

static std::map<std::string, std::string> readKVFile(const std::string& path) {
    std::map<std::string, std::string> kv;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return kv;
}

static void applyPrefs(UiConfig& c, const std::map<std::string, std::string>& kv) {
    auto get = [&](const char* k) -> std::string {
        auto it = kv.find(k);
        return it == kv.end() ? std::string() : it->second;
    };
    try {
        std::string v;
        if (!(v = get("layout")).empty()) c.layout = v;
        if (!(v = get("font_scale")).empty()) c.font_scale = std::stod(v);
        if (!(v = get("corner_radius")).empty()) c.corner_radius = std::stoi(v);
        if (!(v = get("show_art")).empty()) c.show_art = parseBool(v, c.show_art);
        if (!(v = get("show_visualizer")).empty()) c.show_visualizer = parseBool(v, c.show_visualizer);
        if (!(v = get("rounded_art")).empty()) c.rounded_art = parseBool(v, c.rounded_art);
    } catch (...) {}
}

static void applyColors(UiConfig& c, const std::map<std::string, std::string>& kv) {
    auto get = [&](const char* k) -> std::string {
        auto it = kv.find(k);
        return it == kv.end() ? std::string() : it->second;
    };
    std::string v;
    if (!(v = get("bg")).empty() || !(v = get("background")).empty()) c.bg = v;
    if (!(v = get("surface")).empty()) c.surface = v;
    if (!(v = get("surface2")).empty()) c.surface2 = v;
    if (!(v = get("text")).empty()) c.text = v;
    if (!(v = get("muted")).empty()) c.muted = v;
    if (!(v = get("accent")).empty()) c.accent = v;
    if (!(v = get("accent2")).empty()) c.accent2 = v;
    if (!(v = get("border")).empty()) c.border = v;
}

UiConfig loadUiConfig() {
    UiConfig c;
    // Legacy separate files first (read-migration), then the single
    // config file overrides them. Legacy keys like style/opacity/font
    // in old files are ignored.
    applyPrefs(c, readKVFile(uiCfgFile()));
    applyColors(c, readKVFile(themeCfgFile()));
    auto kv = loadConfigFile();
    applyPrefs(c, kv);
    applyColors(c, kv);
    c.font_scale = std::clamp(c.font_scale, 0.7, 2.5);
    c.corner_radius = std::clamp(c.corner_radius, 0, 32);
    return c;
}

void saveUiConfig(const UiConfig& c) {
    // Merge UI preferences into the single config file, preserving
    // playback settings and theme colours already present.
    auto kv = loadConfigFile();
    kv["layout"] = c.layout;
    kv["font_scale"] = std::to_string(c.font_scale);
    kv["corner_radius"] = std::to_string(c.corner_radius);
    kv["show_art"] = c.show_art ? "true" : "false";
    kv["show_visualizer"] = c.show_visualizer ? "true" : "false";
    kv["rounded_art"] = c.rounded_art ? "true" : "false";
    saveConfigFile(kv);
}
