#pragma once
#include <string>
#include <vector>
#include <set>
#include <map>
#include <cstdint>

// The single settings file (~/.config/mozart/config) holds playback
// settings, UI preferences and theme colours as key=value lines.
// Writers merge into the loaded map so saving one group of keys
// never clobbers another group's.
std::map<std::string, std::string> loadConfigFile();
void saveConfigFile(const std::map<std::string, std::string>& kv);

std::vector<std::string> loadLib();
void saveLib(const std::vector<std::string>& files);
std::set<std::string> loadStars();
void saveStars(const std::set<std::string>& stars);
void loadCfg(int& vol, bool& shuf, int& rep, int& lastTrack, int64_t& lastPos, bool& starredOnly);
void saveCfg(int vol, bool shuf, int rep, bool starredOnly, int lastTrack, int64_t lastPos);
void scanDir(const std::string& path, std::vector<std::string>& out);
