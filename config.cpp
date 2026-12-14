#include "config.h"
#include "util.h"
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <algorithm>

namespace fs = std::filesystem;

static std::string cfgDir() {
    const char* x = getenv("XDG_CONFIG_HOME");
    if (x && *x) return std::string(x) + "/mozart";
    const char* h = getenv("HOME");
    return std::string(h ? h : "/tmp") + "/.config/mozart";
}

static std::string cfgFile(const char* name) {
    return cfgDir() + "/" + name;
}

static void ensureDir() {
    fs::create_directories(cfgDir());
}

// Library/starred are evolving state, not preferences: they live in
// the state dir (~/.local/state/mozart), migrated from the config dir
// where they used to be.
static std::string stateDir() {
    const char* x = getenv("XDG_STATE_HOME");
    if (x && *x) return std::string(x) + "/mozart";
    const char* h = getenv("HOME");
    return std::string(h ? h : "/tmp") + "/.local/state/mozart";
}

static std::string stateFile(const char* name) {
    return stateDir() + "/" + name;
}

static void ensureStateDir() {
    fs::create_directories(stateDir());
}

static void migrateFile(const char* name) {
    std::error_code ec;
    fs::path legacy = cfgFile(name);
    fs::path current = stateFile(name);
    if (!fs::exists(current, ec) && fs::exists(legacy, ec)) {
        fs::create_directories(current.parent_path(), ec);
        fs::rename(legacy, current, ec);
    }
}

// The one settings file: ~/.config/mozart/config
std::map<std::string, std::string> loadConfigFile() {
    std::map<std::string, std::string> kv;
    std::ifstream in(cfgFile("config"));
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return kv;
}

void saveConfigFile(const std::map<std::string, std::string>& kv) {
    ensureDir();
    std::ofstream out(cfgFile("config"));
    // Written grouped by section (not alphabetical) so settings of
    // different kinds stay together and the file stays readable.
    static const std::vector<std::pair<const char*, std::vector<const char*>>> groups = {
        {"# Playback", {"volume", "shuffle", "repeat", "starred_only", "last_track", "last_position"}},
        {"# UI settings", {"layout", "font_scale", "corner_radius", "show_art", "show_visualizer", "rounded_art"}},
        {"# Theme", {"bg", "background", "surface", "surface2", "text", "muted", "accent", "accent2", "border"}},
    };
    std::set<std::string> written;
    bool first = true;
    for (auto& [header, keys] : groups) {
        bool any = false;
        for (auto* k : keys) if (kv.count(k)) { any = true; break; }
        if (!any) continue;
        if (!first) out << '\n';
        first = false;
        out << header << '\n';
        for (auto* k : keys) {
            auto it = kv.find(k);
            if (it == kv.end()) continue;
            out << it->first << '=' << it->second << '\n';
            written.insert(it->first);
        }
    }
    bool otherHead = false;
    for (auto& [k, v] : kv) {
        if (written.count(k)) continue;
        if (!otherHead) {
            if (!first) out << '\n';
            out << "# Other\n";
            otherHead = true;
        }
        out << k << '=' << v << '\n';
    }
}

std::vector<std::string> loadLib() {
    migrateFile("library");
    std::vector<std::string> files;
    std::ifstream in(stateFile("library"));
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && fs::exists(line))
            files.push_back(line);
    }
    return files;
}

void saveLib(const std::vector<std::string>& files) {
    migrateFile("library");
    ensureStateDir();
    std::ofstream out(stateFile("library"));
    for (auto& f : files) out << f << '\n';
}

std::set<std::string> loadStars() {
    migrateFile("starred");
    std::set<std::string> stars;
    std::ifstream in(stateFile("starred"));
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty()) stars.insert(line);
    }
    return stars;
}

void saveStars(const std::set<std::string>& stars) {
    migrateFile("starred");
    ensureStateDir();
    std::ofstream out(stateFile("starred"));
    for (auto& s : stars) out << s << '\n';
}

void loadCfg(int& vol, bool& shuf, int& rep, int& lastTrack, int64_t& lastPos, bool& starredOnly) {
    auto kv = loadConfigFile();
    auto get = [&](const char* k) -> std::string {
        auto it = kv.find(k);
        return it == kv.end() ? std::string() : it->second;
    };
    try {
        std::string v;
        if (!(v = get("volume")).empty()) vol = std::stoi(v);
        if (!(v = get("shuffle")).empty()) shuf = (v == "true");
        if (!(v = get("repeat")).empty()) rep = std::stoi(v);
        if (!(v = get("last_track")).empty()) lastTrack = std::stoi(v);
        if (!(v = get("last_position")).empty()) lastPos = std::stoll(v);
        if (!(v = get("starred_only")).empty()) starredOnly = (v == "true");
    } catch (...) {}
}

void saveCfg(int vol, bool shuf, int rep, bool starredOnly, int lastTrack, int64_t lastPos) {
    // Merge into whatever is already in the file so UI/theme keys survive.
    auto kv = loadConfigFile();
    kv["volume"] = std::to_string(vol);
    kv["shuffle"] = shuf ? "true" : "false";
    kv["repeat"] = std::to_string(rep);
    kv["starred_only"] = starredOnly ? "true" : "false";
    kv["last_track"] = std::to_string(lastTrack);
    kv["last_position"] = std::to_string(lastPos);
    saveConfigFile(kv);
}

void scanDir(const std::string& path, std::vector<std::string>& out) {
    try {
        for (auto& entry : fs::recursive_directory_iterator(path)) {
            if (entry.is_regular_file() && isMedia(entry.path().extension().string())) {
                auto p = entry.path().string();
                if (std::find(out.begin(), out.end(), p) == out.end())
                    out.push_back(p);
            }
        }
    } catch (...) {}
}
