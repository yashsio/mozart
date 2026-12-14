#include "player.h"
#include "util.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>

namespace fs = std::filesystem;

static libvlc_instance_t* createVlcInstance() {
    // --no-video: video containers play their audio track only, with
    // no video window and no wasted video decoding.
    const char* argv[] = {"player", "-q", "--no-video"};
    return libvlc_new(3, argv);
}

Player::Player()
    : m_inst(createVlcInstance())
    , m_mp(m_inst ? libvlc_media_player_new(m_inst) : nullptr)
    , m_idx(-1)
    , m_shufPos(0)
    , m_playing(false)
    , m_paused(false)
    , m_vol(70)
    , m_repeat(0)
    , m_shuffle(false)
{
    if (m_mp) attach();
}

Player::~Player() {
    if (m_mp) {
        libvlc_media_player_stop(m_mp);
        libvlc_media_player_release(m_mp);
    }
    if (m_inst) libvlc_release(m_inst);
}

void Player::attach() {
    auto* em = libvlc_media_player_event_manager(m_mp);
    libvlc_event_attach(em, libvlc_MediaPlayerEndReached, onEvent, this);
    libvlc_event_attach(em, libvlc_MediaPlayerPlaying, onEvent, this);
    libvlc_event_attach(em, libvlc_MediaPlayerPaused, onEvent, this);
    libvlc_event_attach(em, libvlc_MediaPlayerStopped, onEvent, this);
    libvlc_event_attach(em, libvlc_MediaPlayerMediaChanged, onEvent, this);
}

void Player::fillMeta(libvlc_media_t* media) {
    auto get = [&](libvlc_meta_t t) -> std::string {
        const char* s = media ? libvlc_media_get_meta(media, t) : nullptr;
        return s ? std::string(s) : std::string();
    };
    // Merge, don't overwrite: the MediaChanged event can fire with a
    // not-yet-parsed media whose meta is empty, and must not clobber
    // values already read at parse time in loadTrack (which clears
    // the fields first for each new track).
    std::string title = get(libvlc_meta_Title);
    if (!title.empty()) m_title = stripAudioExt(title);
    else if (m_title.empty() && m_idx >= 0 && m_idx < (int)m_files.size())
        m_title = stripExt(m_files[m_idx]);
    if (auto v = get(libvlc_meta_Artist); !v.empty()) m_artist = v;
    if (auto v = get(libvlc_meta_Album); !v.empty()) m_album = v;
    if (auto v = get(libvlc_meta_Genre); !v.empty()) m_genre = v;
    if (auto v = get(libvlc_meta_Date); !v.empty()) m_date = v;

    std::string art = get(libvlc_meta_ArtworkURL);
    if (art.rfind("file://", 0) == 0 && m_artworkPath.empty()) {
        std::string p = art.substr(7);
        // libVLC art-cache URLs are percent-encoded; decode %XX.
        std::string dec;
        for (size_t i = 0; i < p.size(); i++) {
            if (p[i] == '%' && i + 2 < p.size()) {
                auto hv = [](char c) -> int {
                    if (c >= '0' && c <= '9') return c - '0';
                    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                    return 0;
                };
                dec += (char)(hv(p[i + 1]) * 16 + hv(p[i + 2]));
                i += 2;
            } else dec += p[i];
        }
        std::error_code ec;
        if (fs::exists(dec, ec)) m_artworkPath = dec;
    }
    // Embedded pictures (m4a/mp3 cover art) arrive as media attachments
    // rather than a file:// ArtworkURL; handled in tryExtractArtwork().
    tryExtractArtwork(media);
}

static std::string b64Decode(const std::string& in) {
    static const std::string tbl =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    int val = 0, bits = -8;
    for (char c : in) {
        auto p = tbl.find(c);
        if (p == std::string::npos) continue;
        val = (val << 6) | (int)p;
        bits += 6;
        if (bits >= 0) {
            out += (char)((val >> bits) & 0xFF);
            bits -= 8;
        }
    }
    return out;
}

void Player::tryExtractArtwork(libvlc_media_t* media) {
    if (!m_artworkPath.empty() || !media) return;
    // Some libVLC tag modules hand embedded art back as a data: URI in
    // the ArtworkURL meta. Decode it to a cache file the UI can load.
    const char* art = libvlc_media_get_meta(media, libvlc_meta_ArtworkURL);
    if (!art) return;
    std::string a(art);
    const std::string prefix = "data:image/";
    if (a.rfind(prefix, 0) != 0) return;
    auto comma = a.find(',');
    if (comma == std::string::npos) return;
    std::string header = a.substr(0, comma);
    std::string bytes = b64Decode(a.substr(comma + 1));
    if (bytes.empty()) return;
    std::string ext = header.find("png") != std::string::npos ? ".png" : ".jpg";
    const char* xdg = getenv("XDG_CACHE_HOME");
    const char* home = getenv("HOME");
    fs::path dir = (xdg && *xdg) ? fs::path(xdg) / "mozart" / "art"
                                 : fs::path(home ? home : "/tmp") / ".cache" / "mozart" / "art";
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::string key = (m_idx >= 0 && m_idx < (int)m_files.size()) ? m_files[m_idx] : a.substr(0, 64);
    unsigned long h = 5381;
    for (char c : key) h = h * 33 + (unsigned char)c;
    fs::path out = dir / (std::to_string(h) + ext);
    if (!fs::exists(out, ec)) {
        std::ofstream f(out, std::ios::binary);
        f << bytes;
    }
    if (fs::exists(out, ec)) m_artworkPath = out.string();
}

void Player::onEvent(const libvlc_event_t* ev, void* ptr) {
    auto* p = static_cast<Player*>(ptr);
    switch (ev->type) {
    case libvlc_MediaPlayerEndReached:
        p->m_needAdvance = 1;
        break;
    case libvlc_MediaPlayerPlaying:
        p->m_playing = true;
        p->m_paused = false;
        break;
    case libvlc_MediaPlayerPaused:
        p->m_playing = false;
        p->m_paused = true;
        break;
    case libvlc_MediaPlayerStopped:
        p->m_playing = false;
        p->m_paused = false;
        break;
    case libvlc_MediaPlayerMediaChanged: {
        if (!p->m_mp) break;
        auto* media = libvlc_media_player_get_media(p->m_mp);
        if (!media) break;
        p->fillMeta(media);
        libvlc_media_release(media);
        break;
    }
    default: break;
    }
}

void Player::load(const std::vector<std::string>& files) {
    m_files = files;
    m_shuf.clear();
    m_shufPos = 0;
    m_idx = -1;
    if (m_shuffle && !m_files.empty()) {
        m_shuf.resize(m_files.size());
        for (size_t i = 0; i < m_files.size(); i++) m_shuf[i] = (int)i;
        std::shuffle(m_shuf.begin(), m_shuf.end(), std::mt19937(std::random_device()()));
    }
    if (!m_files.empty()) loadTrack(0);
}

void Player::loadTrack(int idx) {
    if (idx < 0 || idx >= (int)m_files.size()) return;
    if (!m_mp) return;
    m_idx = idx;

    auto* media = libvlc_media_new_path(m_inst, m_files[idx].c_str());
    if (!media) return;

    libvlc_media_parse_with_options(media, libvlc_media_parse_local, -1);
    // The 3.x preparser is async; briefly wait so meta is ready now
    // instead of racing the MediaChanged event later.
    for (int i = 0; i < 50 && libvlc_media_get_parsed_status(media) == 0; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));

    m_title.clear();
    m_artist.clear();
    m_album.clear();
    m_genre.clear();
    m_date.clear();
    m_artworkPath.clear();
    fillMeta(media);
    // Video-only files have nothing to play in audio-only mode:
    // remember that so play paths skip them instead of instantly
    // hitting end-of-stream.
    m_hasAudio = false;
    {
        libvlc_media_track_t** tracks = nullptr;
        unsigned n = libvlc_media_tracks_get(media, &tracks);
        for (unsigned i = 0; i < n; i++)
            if (tracks[i] && tracks[i]->i_type == libvlc_track_audio) m_hasAudio = true;
        if (tracks) libvlc_media_tracks_release(tracks, n);
    }

    libvlc_media_player_set_media(m_mp, media);
    libvlc_media_release(media);
}

void Player::setFiles(const std::vector<std::string>& files) {
    std::string curPath;
    if (m_idx >= 0 && m_idx < (int)m_files.size())
        curPath = m_files[m_idx];

    m_files = files;
    m_shuf.clear();
    m_shufPos = 0;

    if (!curPath.empty()) {
        auto it = std::find(m_files.begin(), m_files.end(), curPath);
        if (it != m_files.end()) {
            m_idx = (int)(it - m_files.begin());
        } else {
            m_idx = -1;
            m_playing = false;
            m_paused = false;
            m_title.clear();
            m_artist.clear();
            m_album.clear();
            m_genre.clear();
            m_date.clear();
            m_artworkPath.clear();
            if (m_mp) libvlc_media_player_stop(m_mp);
        }
    } else {
        m_idx = -1;
    }

    if (m_shuffle && !m_files.empty()) {
        m_shuf.resize(m_files.size());
        for (size_t i = 0; i < m_files.size(); i++) m_shuf[i] = (int)i;
        std::shuffle(m_shuf.begin(), m_shuf.end(), std::mt19937(std::random_device()()));
        if (m_idx >= 0) {
            auto it = std::find(m_shuf.begin(), m_shuf.end(), m_idx);
            if (it != m_shuf.end()) m_shufPos = (int)(it - m_shuf.begin());
        }
    }
}

void Player::play() {
    if (m_files.empty() || !m_mp) return;
    if (m_idx < 0) loadTrack(0);
    if (!m_hasAudio) {
        if ((int)m_files.size() > 1) m_needAdvance = 1;
        return;
    }
    libvlc_media_player_play(m_mp);
}

void Player::pause() {
    if (!m_mp) return;
    libvlc_media_player_pause(m_mp);
}

void Player::toggle() {
    if (isPlaying()) pause();
    else play();
}

void Player::pollAdvance() {
    if (m_needAdvance.exchange(0))
        advance(1);
}

void Player::advance(int dir) {
    if (m_files.empty() || !m_mp) return;

    if (m_repeat == 1 && m_hasAudio) {
        libvlc_media_player_set_time(m_mp, 0);
        libvlc_media_player_play(m_mp);
        return;
    }

    int next;
    if (m_shuffle && !m_shuf.empty()) {
        m_shufPos = (m_shufPos + dir + (int)m_shuf.size()) % m_shuf.size();
        next = m_shuf[m_shufPos];
    } else {
        next = (m_idx + dir + (int)m_files.size()) % m_files.size();
    }

    loadTrack(next);
    if (!m_hasAudio) {
        if ((int)m_files.size() > 1) m_needAdvance = 1;
        return;
    }
    libvlc_media_player_play(m_mp);
}

void Player::next() { advance(1); }

void Player::prev() {
    if (!m_mp) return;
    if (position() > 3000) {
        libvlc_media_player_set_time(m_mp, 0);
        return;
    }
    advance(-1);
}

void Player::seekTo(int64_t ms) {
    if (!m_mp) return;
    libvlc_media_player_set_time(m_mp, ms);
}

void Player::setVolume(int vol) {
    if (!m_mp) return;
    m_vol = std::clamp(vol, 0, 100);
    libvlc_audio_set_volume(m_mp, m_vol);
}

void Player::setShuffle(bool s) {
    m_shuffle = s;
    if (s && !m_files.empty()) {
        m_shuf.resize(m_files.size());
        for (size_t i = 0; i < m_files.size(); i++) m_shuf[i] = (int)i;
        std::shuffle(m_shuf.begin(), m_shuf.end(), std::mt19937(std::random_device()()));
        m_shufPos = 0;
        auto it = std::find(m_shuf.begin(), m_shuf.end(), m_idx);
        if (it != m_shuf.end()) m_shufPos = (int)(it - m_shuf.begin());
    }
}

void Player::setRepeatMode(int m) { m_repeat = m; }

void Player::playIndex(int idx) {
    if (idx < 0 || idx >= (int)m_files.size()) return;
    if (!m_mp) return;
    if (m_shuffle && !m_shuf.empty()) {
        auto it = std::find(m_shuf.begin(), m_shuf.end(), idx);
        if (it != m_shuf.end()) m_shufPos = (int)(it - m_shuf.begin());
    }
    loadTrack(idx);
    if (!m_hasAudio) {
        if ((int)m_files.size() > 1) m_needAdvance = 1;
        return;
    }
    libvlc_media_player_play(m_mp);
}

bool Player::isPlaying() const { return m_playing; }
bool Player::isPaused() const { return m_paused; }

int64_t Player::position() const {
    if (!m_mp) return 0;
    auto t = libvlc_media_player_get_time(m_mp);
    return t >= 0 ? t : 0;
}

int64_t Player::duration() const {
    if (!m_mp) return 0;
    auto t = libvlc_media_player_get_length(m_mp);
    return t >= 0 ? t : 0;
}
