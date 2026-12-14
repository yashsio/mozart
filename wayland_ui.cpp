#define _GNU_SOURCE 1
#include "wayland_ui.h"
#include "player.h"
#include "util.h"
#include "config.h"

#include <wayland-client-protocol.h>
#include <wayland-cursor.h>
#include "xdg-shell-client-protocol.h"

#include <cairo.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <pango/pangocairo.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <poll.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;

// ── small drawing helpers ─────────────────────────────────────────────

static void setRgba(cairo_t* cr, const Rgba& c, double alphaMul = 1.0) {
    cairo_set_source_rgba(cr, c.r, c.g, c.b, std::clamp(c.a * alphaMul, 0.0, 1.0));
}

static void rr(cairo_t* cr, double x, double y, double w, double h, double r) {
    r = std::min(r, std::min(w, h) / 2.0);
    if (r <= 0.01) {
        cairo_rectangle(cr, x, y, w, h);
        return;
    }
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cairo_close_path(cr);
}

enum class Align { Left, Center, Right };

static void drawText(cairo_t* cr, const UiConfig& ui, double x, double y, double w, double h,
                     const std::string& text, double size, int weight, const Rgba& color,
                     Align align = Align::Left, bool ellipsize = true) {
    if (text.empty() || w <= 4 || h <= 4) return;
    PangoLayout* lay = pango_cairo_create_layout(cr);
    PangoFontDescription* fd = pango_font_description_new();
    pango_font_description_set_family(fd, "Monospace");
    pango_font_description_set_absolute_size(fd, size * ui.font_scale * PANGO_SCALE);
    if (weight >= 600) pango_font_description_set_weight(fd, PANGO_WEIGHT_BOLD);
    // Vertical centring from font-wide metrics (not per-glyph ink
    // extents) so symbols like ★/☆/♪ align identically in buttons.
    double lineH;
    {
        PangoContext* ctx = pango_cairo_create_context(cr);
        PangoFontMetrics* metrics = pango_context_get_metrics(ctx, fd, nullptr);
        lineH = metrics ? (pango_font_metrics_get_ascent(metrics) +
                           pango_font_metrics_get_descent(metrics)) / (double)PANGO_SCALE
                        : size * ui.font_scale * 1.3;
        if (metrics) pango_font_metrics_unref(metrics);
        g_object_unref(ctx);
    }
    pango_layout_set_font_description(lay, fd);
    pango_font_description_free(fd);
    pango_layout_set_text(lay, text.c_str(), (int)text.size());
    pango_layout_set_width(lay, (int)(w * PANGO_SCALE));
    if (ellipsize) pango_layout_set_ellipsize(lay, PANGO_ELLIPSIZE_END);
    pango_layout_set_wrap(lay, PANGO_WRAP_WORD_CHAR);
    switch (align) {
        case Align::Left: pango_layout_set_alignment(lay, PANGO_ALIGN_LEFT); break;
        case Align::Center: pango_layout_set_alignment(lay, PANGO_ALIGN_CENTER); break;
        case Align::Right: pango_layout_set_alignment(lay, PANGO_ALIGN_RIGHT); break;
    }
    cairo_save(cr);
    cairo_translate(cr, x, y + std::max(0.0, (h - lineH) / 2.0));
    setRgba(cr, color);
    pango_cairo_show_layout(cr, lay);
    cairo_restore(cr);
    g_object_unref(lay);
}

static std::string initialsOf(const std::string& a, const std::string& b) {
    auto first = [](const std::string& s) -> char {
        for (char ch : s) if (isalnum((unsigned char)ch)) return (char)toupper((unsigned char)ch);
        return '?';
    };
    std::string src = !a.empty() ? a : b;
    std::string out(1, first(src));
    auto sp = src.find(' ');
    if (sp != std::string::npos && sp + 1 < src.size()) out += first(src.substr(sp + 1));
    return out;
}

// ── hit testing ───────────────────────────────────────────────────────

enum HitKind {
    HK_ROW, HK_SEEK, HK_VOL, HK_PREV, HK_PLAY, HK_NEXT, HK_SHUFFLE, HK_REPEAT,
    HK_STAR, HK_GEAR, HK_SEARCH, HK_FILTER, HK_SETROW, HK_SWATCH, HK_HELP,
    HK_CUSTOMIZE
};

struct Hit {
    double x = 0, y = 0, w = 0, h = 0;
    int kind = -1;
    int index = -1;   // playlist row / settings row / swatch index
    bool contains(double px, double py) const {
        return px >= x && px < x + w && py >= y && py < y + h;
    }
};

struct WlBuffer {
    wl_buffer* buf = nullptr;
    uint8_t* data = nullptr;
    int busy = 0;
    cairo_surface_t* surf = nullptr;
};

struct Client {
    wl_display* disp = nullptr;
    wl_compositor* comp = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    wl_keyboard* keyboard = nullptr;
    xdg_wm_base* wm = nullptr;
    wl_output* output = nullptr;
    wl_surface* surface = nullptr;
    wl_surface* cursorSurface = nullptr;
    xdg_surface* xdgSurface = nullptr;
    xdg_toplevel* toplevel = nullptr;
    wl_cursor_theme* cursorTheme = nullptr;
    std::string cursorName;
    uint32_t lastSerial = 0;

    xkb_context* xkbCtx = nullptr;
    xkb_keymap* xkbKeymap = nullptr;
    xkb_state* xkbState = nullptr;
    int ctrlMask = 0;
    bool ctrlDown() const {
        if (!xkbState || !ctrlMask) return false;
        xkb_mod_mask_t mods = xkb_state_serialize_mods(
            xkbState, (xkb_state_component)(XKB_STATE_MODS_DEPRESSED |
                                            XKB_STATE_MODS_LATCHED | XKB_STATE_MODS_LOCKED));
        return (mods & (xkb_mod_mask_t)ctrlMask) != 0;
    }

    int width = 960, height = 620;       // surface (logical) size
    int pendingW = 0, pendingH = 0;
    int scale = 1;
    bool configured = false;
    bool running = true;
    bool dirty = true;

    struct Pool {
        wl_shm_pool* pool = nullptr;
        uint8_t* data = nullptr;
        size_t size = 0;
        int pw = 0, ph = 0, stride = 0;
        WlBuffer bufs[2];
    } pool;

    void destroyPool() {
        for (auto& b : pool.bufs) {
            if (b.surf) { cairo_surface_destroy(b.surf); b.surf = nullptr; }
            if (b.buf) { wl_buffer_destroy(b.buf); b.buf = nullptr; }
            b.busy = 0;
        }
        if (pool.pool) { wl_shm_pool_destroy(pool.pool); pool.pool = nullptr; }
        if (pool.data) { munmap(pool.data, pool.size); pool.data = nullptr; }
        pool.size = 0; pool.pw = pool.ph = pool.stride = 0;
    }

    bool createPool() {
        destroyPool();
        int pw = width * scale, ph = height * scale;
        if (pw <= 0 || ph <= 0) return false;
        int stride = pw * 4;
        size_t bufSize = (size_t)stride * ph;
        size_t total = bufSize * 2;
        int fd = memfd_create("mozart-buffer", MFD_CLOEXEC);
        if (fd < 0) return false;
        if (ftruncate(fd, (off_t)total) != 0) { close(fd); return false; }
        void* data = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (data == MAP_FAILED) { close(fd); return false; }
        pool.data = (uint8_t*)data;
        pool.size = total;
        pool.pw = pw; pool.ph = ph; pool.stride = stride;
        pool.pool = wl_shm_create_pool(shm, fd, (int)total);
        close(fd);  // pool holds its own reference now
        return pool.pool != nullptr;
    }
};

// Buffer release needs the index; attach per-buffer via proxy user data.
static void bufferRelease(void* data, wl_buffer* buf) {
    (void)buf;
    if (data) *(int*)data = 0;
}

// ── application state ─────────────────────────────────────────────────

struct TrackMeta {
    std::string title, artist, album, artwork;
    int64_t durationMs = 0;
    bool done = false;
    bool hasAudio = true;
};

struct App {
    Player& player;
    std::vector<std::string>& files;
    std::set<std::string>& starred;
    int& volume;
    bool& shuffle;
    int& repeat;
    bool& showStarredOnly;
    UiConfig& ui;
    const std::atomic<bool>& quitSignal;

    int sel = 0;
    int scrollOff = 0;
    bool searchMode = false;
    std::string searchQuery;
    bool inputMode = false;
    std::string inputBuffer;
    bool showHelp = false;
    bool showSettings = false;
    int settingsSel = 0;
    std::string status;
    std::chrono::steady_clock::time_point statusUntil{};
    int prevTrack = -2;
    double mouseX = -1, mouseY = -1;
    bool seeking = false, volDrag = false;
    double seekBarX = 0, seekBarW = 1;
    double volBarX = 0, volBarW = 1;
    std::vector<Hit> hits;
    std::vector<int> visibleIdx;
    GdkPixbuf* art = nullptr;
    std::string artPath;
    int autosaveTick = 0;
    double scrollAcc = 0;
    std::map<std::string, TrackMeta> metaCache;
    mutable std::mutex metaMutex;
    std::thread metaThread;
    std::atomic<bool> metaStop{false};
    std::map<std::string, GdkPixbuf*> thumbs;

    App(Player& p, std::vector<std::string>& f, std::set<std::string>& s,
        int& v, bool& sh, int& r, bool& so, UiConfig& u, const std::atomic<bool>& q)
        : player(p), files(f), starred(s), volume(v), shuffle(sh), repeat(r),
          showStarredOnly(so), ui(u), quitSignal(q) {}

    bool isVis(int i) const {
        if (i < 0 || i >= (int)files.size()) return false;
        if (showStarredOnly && !starred.count(files[i])) return false;
        return matchesQuery(files[i], searchQuery);
    }
    void rebuildVisible() {
        visibleIdx.clear();
        for (int i = 0; i < (int)files.size(); i++)
            if (isVis(i)) visibleIdx.push_back(i);
    }
    int visPosOf(int idx) const {
        for (int i = 0; i < (int)visibleIdx.size(); i++)
            if (visibleIdx[i] == idx) return i;
        return -1;
    }
    void clampSel() {
        rebuildVisible();
        if (visibleIdx.empty()) { sel = 0; return; }
        if (visPosOf(sel) < 0) sel = visibleIdx[0];
        sel = std::clamp(sel, 0, (int)files.size() - 1);
        if (!files.empty() && visPosOf(sel) < 0) sel = visibleIdx[0];
    }
    void moveSel(int dir) {
        rebuildVisible();
        int p = visPosOf(sel);
        if (p < 0) return;
        p = std::clamp(p + dir, 0, (int)visibleIdx.size() - 1);
        sel = visibleIdx[p];
    }
    void toast(const std::string& s) {
        status = s;
        statusUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(2200);
    }
    void saveAll() {
        int64_t pos = (player.isPlaying() || player.isPaused()) ? player.position() : 0;
        saveCfg(volume, shuffle, repeat, showStarredOnly, player.currentIndex(), pos);
        saveStars(starred);
        saveLib(files);
        saveUiConfig(ui);
    }
    void playSelected() {
        if (sel >= 0 && sel < (int)files.size()) {
            player.playIndex(sel);
            toast("Now playing");
        }
    }
    // Corner radius actually used for a given wanted radius: sharp
    // (0) by default, capped at the user's configured radius.
    double rad(double wanted) const {
        return std::min(wanted, (double)std::max(0, ui.corner_radius));
    }
    void zoomBy(int steps) {
        ui.font_scale = std::clamp(ui.font_scale + steps * 0.1, 0.7, 2.5);
        saveUiConfig(ui);
        char b[32];
        snprintf(b, sizeof b, "Zoom %d%%", (int)lround(ui.font_scale * 100));
        toast(b);
    }

    void applySetting(int row, int dir) {
        switch (row) {
            case 0: ui.cycleLayout(dir); break;
            case 1: ui.font_scale = std::clamp(ui.font_scale + dir * 0.1, 0.7, 2.5); break;
            case 2: ui.corner_radius = std::clamp(ui.corner_radius + dir * 2, 0, 32); break;
            case 3: ui.show_art = !ui.show_art; break;
            case 4: ui.show_visualizer = !ui.show_visualizer; break;
            case 5: ui.rounded_art = !ui.rounded_art; break;
        }
        saveUiConfig(ui);
    }
    std::string settingValue(int row) {
        char buf[64];
        switch (row) {
            case 0: return ui.layout;
            case 1: snprintf(buf, sizeof buf, "%d%% (Ctrl+\u00b1)", (int)lround(ui.font_scale * 100)); return buf;
            case 2: return std::to_string(ui.corner_radius) + "px";
            case 3: return ui.show_art ? "On" : "Off";
            case 4: return ui.show_visualizer ? "On" : "Off";
            case 5: return ui.rounded_art ? "On" : "Off";
        }
        return "";
    }

    // returns false when the app should quit
    bool handleKey(uint32_t sym, const std::string& utf8, bool ctrl = false);
    void handleClick(double x, double y);
    void draw(cairo_t* cr, int w, int h);
    void drawArt(cairo_t* cr, double x, double y, double w, double h, const Palette& pal, bool flat = false);
    void drawPlaylist(cairo_t* cr, double x, double y, double w, double h, const Palette& pal);
    double drawControls(cairo_t* cr, double x, double y, double w, const Palette& pal, bool compactBar);
    void drawSettings(cairo_t* cr, int w, int h, const Palette& pal);
    void drawHelp(cairo_t* cr, int w, int h, const Palette& pal);
    void drawCleanLayout(cairo_t* cr, int w, int h, const Palette& pal);
    void startMetaScan();
    void stopMetaScan();
    bool metaAllDone();
    TrackMeta metaFor(const std::string& path);
    void ensureArt();
    void addHit(double x, double y, double w, double h, int kind, int index = -1) {
        hits.push_back({x, y, w, h, kind, index});
    }
};

static cairo_surface_t* pixbufSurface(GdkPixbuf* pix) {
    if (!pix) return nullptr;
    int pw = gdk_pixbuf_get_width(pix), ph = gdk_pixbuf_get_height(pix);
    cairo_surface_t* ps = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
    if (!ps || cairo_surface_status(ps) != CAIRO_STATUS_SUCCESS) return nullptr;
    GBytes* bytes = gdk_pixbuf_read_pixel_bytes(pix);
    gsize len = 0;
    const uint8_t* src = (const uint8_t*)g_bytes_get_data(bytes, &len);
    uint8_t* dst = cairo_image_surface_get_data(ps);
    int dstride = cairo_image_surface_get_stride(ps);
    int sstride = gdk_pixbuf_get_rowstride(pix);
    int ch = gdk_pixbuf_get_n_channels(pix);
    bool alpha = gdk_pixbuf_get_has_alpha(pix);
    for (int yy = 0; yy < ph; yy++) {
        const uint8_t* srow = src + (size_t)yy * sstride;
        uint32_t* drow = (uint32_t*)(dst + (size_t)yy * dstride);
        for (int xx = 0; xx < pw; xx++) {
            const uint8_t* px = srow + (size_t)xx * ch;
            uint32_t a = alpha ? px[3] : 255;
            drow[xx] = ((a * px[2] / 255) << 16) | ((a * px[1] / 255) << 8) |
                       (a * px[0] / 255) | (a << 24);
        }
    }
    cairo_surface_mark_dirty(ps);
    g_bytes_unref(bytes);
    return ps;
}

static void paintPixbufCover(cairo_t* cr, GdkPixbuf* pix, double x, double y, double w, double h) {
    cairo_surface_t* ps = pixbufSurface(pix);
    if (!ps) return;
    int pw = gdk_pixbuf_get_width(pix), ph = gdk_pixbuf_get_height(pix);
    double s = std::max(w / pw, h / ph);
    cairo_save(cr);
    cairo_translate(cr, x + w / 2, y + h / 2);
    cairo_scale(cr, s, s);
    cairo_translate(cr, -pw / 2.0, -ph / 2.0);
    cairo_set_source_surface(cr, ps, 0, 0);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_surface_destroy(ps);
}

void App::ensureArt() {
    std::string p = player.currentArtwork();
    if (p == artPath) return;
    artPath = p;
    if (art) { g_object_unref(art); art = nullptr; }
    if (!p.empty()) {
        GError* err = nullptr;
        art = gdk_pixbuf_new_from_file(p.c_str(), &err);
        if (err) g_error_free(err);
    }
}

TrackMeta App::metaFor(const std::string& path) {
    std::lock_guard<std::mutex> lk(metaMutex);
    auto it = metaCache.find(path);
    return it != metaCache.end() ? it->second : TrackMeta{};
}

bool App::metaAllDone() {
    std::lock_guard<std::mutex> lk(metaMutex);
    for (auto& f : files) {
        auto it = metaCache.find(f);
        if (it == metaCache.end() || !it->second.done) return false;
    }
    return true;
}

static std::string urlDecodePath(const std::string& p) {
    std::string out;
    auto hv = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return 0;
    };
    for (size_t i = 0; i < p.size(); i++) {
        if (p[i] == '%' && i + 2 < p.size()) {
            out += (char)(hv(p[i + 1]) * 16 + hv(p[i + 2]));
            i += 2;
        } else out += p[i];
    }
    return out;
}

void App::startMetaScan() {
    stopMetaScan();
    metaStop = false;
    std::vector<std::string> snapshot = files;
    metaThread = std::thread([this, snapshot]() {
        const char* sargv[] = {"mozart-scan", "-q"};
        libvlc_instance_t* inst = libvlc_new(2, sargv);
        if (!inst) return;
        for (auto& path : snapshot) {
            if (metaStop.load()) break;
            {
                std::lock_guard<std::mutex> lk(metaMutex);
                auto it = metaCache.find(path);
                if (it != metaCache.end() && it->second.done) continue;
            }
            TrackMeta tm;
            tm.done = true;
            libvlc_media_t* media = libvlc_media_new_path(inst, path.c_str());
            if (media) {
                // libVLC 3.x parse_with_options is async: wait for the
                // preparser to finish (status 0 = not started yet).
                libvlc_media_parse_with_options(media, libvlc_media_parse_local, -1);
                for (int i = 0; i < 600 && !metaStop.load(); i++) {
                    if (libvlc_media_get_parsed_status(media) != 0) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                auto get = [&](libvlc_meta_t t) -> std::string {
                    const char* s = libvlc_media_get_meta(media, t);
                    return s ? std::string(s) : std::string();
                };
                tm.title = get(libvlc_meta_Title);
                tm.artist = get(libvlc_meta_Artist);
                tm.album = get(libvlc_meta_Album);
                std::string art = get(libvlc_meta_ArtworkURL);
                if (art.rfind("file://", 0) == 0) {
                    std::string dec = urlDecodePath(art.substr(7));
                    std::error_code ec;
                    if (fs::exists(dec, ec)) tm.artwork = dec;
                }
                int64_t dur = libvlc_media_get_duration(media);
                if (dur > 0) tm.durationMs = dur;
                tm.hasAudio = false;
                {
                    libvlc_media_track_t** tracks = nullptr;
                    unsigned n = libvlc_media_tracks_get(media, &tracks);
                    for (unsigned i = 0; i < n; i++)
                        if (tracks[i] && tracks[i]->i_type == libvlc_track_audio) tm.hasAudio = true;
                    if (tracks) libvlc_media_tracks_release(tracks, n);
                }
                libvlc_media_release(media);
            }
            if (metaStop.load()) break;
            if (getenv("MOZART_SCAN_DEBUG"))
                fprintf(stderr, "scan %s -> title='%s' artist='%s' album='%s' dur=%lld art='%s'\n",
                        path.c_str(), tm.title.c_str(), tm.artist.c_str(), tm.album.c_str(),
                        (long long)tm.durationMs, tm.artwork.c_str());
            std::lock_guard<std::mutex> lk(metaMutex);
            metaCache[path] = tm;
        }
        libvlc_release(inst);
    });
}

void App::stopMetaScan() {
    metaStop = true;
    if (metaThread.joinable()) metaThread.join();
}

static void drawVisualizer(cairo_t* cr, double x, double y, double w, double h,
                           const Palette& pal, bool playing, double cornerR = 0) {
    if (w < 40 || h < 8) return;
    double t = std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    int n = std::max(8, (int)(w / 16));
    double gap = 5, bw = (w - gap * (n - 1)) / n;
    cairo_pattern_t* grad = cairo_pattern_create_linear(x, y + h, x, y);
    cairo_pattern_add_color_stop_rgba(grad, 0, pal.accent2.r, pal.accent2.g, pal.accent2.b, 0.95);
    cairo_pattern_add_color_stop_rgba(grad, 1, pal.accent.r, pal.accent.g, pal.accent.b, 0.95);
    cairo_set_source(cr, grad);
    for (int i = 0; i < n; i++) {
        double v = 0.22 + 0.63 * pow(fabs(sin(t * (1.05 + 0.11 * i) + i * 1.71)), 1.4);
        v *= 0.65 + 0.35 * sin(t * 0.6 + i * 0.9);
        v = std::clamp(v, 0.05, 1.0) * (playing ? 1.0 : 0.14);
        double bh = std::max(3.0, v * h);
        rr(cr, x + i * (bw + gap), y + h - bh, bw, bh,
           cornerR <= 0 ? 0 : std::min(4.0, bw / 2));
        cairo_fill(cr);
    }
    cairo_pattern_destroy(grad);
    setRgba(cr, pal.border);
    cairo_rectangle(cr, x, y + h - 1, w, 1);
    cairo_fill(cr);
}

void App::drawArt(cairo_t* cr, double x, double y, double w, double h, const Palette& pal, bool flat) {
    if (w < 8 || h < 8) return;
    double r = ui.rounded_art ? ui.corner_radius : 0;
    cairo_save(cr);
    rr(cr, x, y, w, h, r);
    cairo_clip(cr);
    ensureArt();
    if (art) {
        paintPixbufCover(cr, art, x, y, w, h);
    } else if (flat) {
        setRgba(cr, pal.surface2);
        cairo_paint(cr);
        drawText(cr, ui, x, y, w, h, initialsOf(player.currentArtist(), player.currentTitle()),
                 std::min(w, h) * 0.32, 700, pal.muted, Align::Center);
    } else {
        cairo_pattern_t* grad = cairo_pattern_create_linear(x, y, x + w, y + h);
        cairo_pattern_add_color_stop_rgba(grad, 0, pal.accent.r, pal.accent.g, pal.accent.b, 1);
        cairo_pattern_add_color_stop_rgba(grad, 1, pal.accent2.r, pal.accent2.g, pal.accent2.b, 1);
        cairo_set_source(cr, grad);
        cairo_paint(cr);
        cairo_pattern_destroy(grad);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.10);
        cairo_arc(cr, x + w * 0.82, y + h * 0.2, w * 0.22, 0, 2 * M_PI);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.08);
        cairo_arc(cr, x + w * 0.12, y + h * 0.9, w * 0.18, 0, 2 * M_PI);
        cairo_fill(cr);
        drawText(cr, ui, x, y, w, h, initialsOf(player.currentArtist(), player.currentTitle()),
                 std::min(w, h) * 0.34, 700, {1, 1, 1, 0.92}, Align::Center);
    }
    cairo_restore(cr);
    if (r > 0) {
        rr(cr, x, y, w, h, r);
        setRgba(cr, pal.border, 0.7);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
    }
}

static void circleBtn(cairo_t* cr, double cx, double cy, double r, bool filled,
                      const Rgba& fill, const Rgba& border, double cornerR = 1e9) {
    if (cornerR < r * 0.9) {
        rr(cr, cx - r, cy - r, 2 * r, 2 * r, cornerR);
    } else {
        cairo_arc(cr, cx, cy, r, 0, 2 * M_PI);
    }
    if (filled) { setRgba(cr, fill); cairo_fill(cr); }
    else {
        setRgba(cr, border);
        cairo_set_line_width(cr, 1.2);
        cairo_stroke(cr);
    }
}

static void drawTransportGlyph(cairo_t* cr, double cx, double cy, double s,
                               bool playing, int kind, const Rgba& color) {
    // kind: 0 prev, 1 play/pause, 2 next
    setRgba(cr, color);
    if (kind == 1) {
        if (playing) {
            double bw = s * 0.22, gap = s * 0.18;
            cairo_rectangle(cr, cx - gap / 2 - bw, cy - s / 2, bw, s);
            cairo_rectangle(cr, cx + gap / 2, cy - s / 2, bw, s);
        } else {
            cairo_move_to(cr, cx - s * 0.32, cy - s * 0.52);
            cairo_line_to(cr, cx + s * 0.48, cy);
            cairo_line_to(cr, cx - s * 0.32, cy + s * 0.52);
            cairo_close_path(cr);
        }
        cairo_fill(cr);
        return;
    }
    double dir = kind == 2 ? 1 : -1;
    cairo_move_to(cr, cx - dir * s * 0.42, cy - s * 0.5);
    cairo_line_to(cr, cx + dir * s * 0.34, cy);
    cairo_line_to(cr, cx - dir * s * 0.42, cy + s * 0.5);
    cairo_close_path(cr);
    cairo_fill(cr);
    double bx = cx + dir * s * 0.44;
    cairo_rectangle(cr, std::min(bx, bx + dir * s * 0.16), cy - s * 0.5,
                    s * 0.16, s);
    cairo_fill(cr);
}

double App::drawControls(cairo_t* cr, double x, double y, double w, const Palette& pal, bool compactBar) {
    double ZS = std::clamp(ui.font_scale, 1.0, 1.6);
    double fsW = std::max(1.0, ui.font_scale);
    double cy = y + 22 * ZS;
    double playR = (compactBar ? 19 : 24) * ZS;
    double btnR = 17 * ZS;
    double tg = 52 * ZS;
    double cx;
    if (compactBar) cx = x + 118 * ZS;
    else {
        double centered = x + w / 2;
        bool willWrap = centered + 84 * ZS + 240 * fsW > x + w - 8;
        cx = willWrap ? centered : centered - 40 * ZS;
    }

    // Prev / Play / Next
    circleBtn(cr, cx - tg, cy, btnR, false, pal.surface2, pal.border, ui.corner_radius);
    drawTransportGlyph(cr, cx - tg, cy, btnR, false, 0, pal.text);
    addHit(cx - tg - btnR - 2, cy - btnR - 2, btnR * 2 + 4, btnR * 2 + 4, HK_PREV);

    Rgba playCol = player.isPlaying() ? pal.accent2 : pal.accent;
    circleBtn(cr, cx, cy, playR, true, playCol, playCol, ui.corner_radius);
    drawTransportGlyph(cr, cx, cy, 22 * ZS, player.isPlaying(), 1, {1, 1, 1, 1});
    addHit(cx - playR - 2, cy - playR - 2, playR * 2 + 4, playR * 2 + 4, HK_PLAY);

    circleBtn(cr, cx + tg, cy, btnR, false, pal.surface2, pal.border, ui.corner_radius);
    drawTransportGlyph(cr, cx + tg, cy, btnR, false, 2, pal.text);
    addHit(cx + tg - btnR - 2, cy - btnR - 2, btnR * 2 + 4, btnR * 2 + 4, HK_NEXT);

    // Shuffle / Repeat / Star pills: right of transport when there is
    // room, wrapped onto a second row in narrow (sidebar) panes.
    double px = cx + 84 * ZS;
    double pillY = cy;
    double pillH = 30 * ZS;
    if (px + 240 * fsW > x + w - 8) { px = x + 10; pillY = cy + playR + pillH / 2 + 10 * ZS; }
    auto pill = [&](double pw, const char* label, bool active, int kind, const Rgba& activeCol) {
        if (px + pw > x + w - 8 && px > x + 12) { px = x + 10; pillY += pillH + 8 * ZS; }
        rr(cr, px, pillY - pillH / 2, pw, pillH, rad(15 * ZS));
        if (active) { setRgba(cr, activeCol, 0.28); cairo_fill(cr); }
        else { setRgba(cr, pal.surface2); cairo_fill(cr); }
        rr(cr, px, pillY - pillH / 2, pw, pillH, rad(15 * ZS));
        setRgba(cr, active ? activeCol : pal.border, active ? 0.9 : 1);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
        drawText(cr, ui, px, pillY - pillH / 2, pw, pillH, label, 12, active ? 700 : 400,
                 active ? activeCol : pal.muted, Align::Center);
        addHit(px, pillY - pillH / 2, pw, pillH, kind);
        px += pw + 8 * ZS;
    };
    pill(70 * fsW, "Shuffle", shuffle, HK_SHUFFLE, pal.accent);
    pill(64 * fsW, repeat == 1 ? "Rep 1" : "Repeat", repeat != 0, HK_REPEAT, pal.accent2);
    bool curStar = player.currentIndex() >= 0 && player.currentIndex() < (int)files.size() &&
                   starred.count(files[player.currentIndex()]);
    pill(54 * fsW, curStar ? "★ Star" : "☆ Star", curStar, HK_STAR, pal.accent2);

    // Customize button far right (second row when pills wrapped)
    double cw = 86 * fsW;
    double custY = (pillY != cy) ? pillY : cy;
    double custX = (pillY != cy) ? px + 8 * ZS : x + w - cw;
    if (custX + cw > x + w + 2) { custX = x + 10; custY += pillH + 8 * ZS; }
    rr(cr, custX, custY - pillH / 2, cw, pillH, rad(15 * ZS));
    setRgba(cr, pal.surface2); cairo_fill(cr);
    rr(cr, custX, custY - pillH / 2, cw, pillH, rad(15 * ZS));
    setRgba(cr, pal.border); cairo_set_line_width(cr, 1); cairo_stroke(cr);
    drawText(cr, ui, custX, custY - pillH / 2, cw, pillH, "Style", 12, 600, pal.text, Align::Center);
    addHit(custX, custY - pillH / 2, cw, pillH, HK_CUSTOMIZE);

    // Volume slider (hidden in compact bar, where width is precious).
    // Right of the pills when there is room, otherwise far left.
    if (!compactBar && w > 560) {
        double vw = 110;
        double rightVx = x + w - cw - vw - 18;
        double vx = (pillY != cy || rightVx > px + 10) ? rightVx : x + 44;
        double vy = cy - 3;
        drawText(cr, ui, vx - 34, cy - 13, 30, 26, "Vol", 12, 400, pal.muted, Align::Right);
        rr(cr, vx, vy, vw, 6, rad(3));
        setRgba(cr, pal.surface2); cairo_fill(cr);
        double frac = std::clamp(volume / 100.0, 0.0, 1.0);
        if (frac > 0.01) {
            rr(cr, vx, vy, vw * frac, 6, rad(3));
            setRgba(cr, pal.accent); cairo_fill(cr);
        }
        cairo_arc(cr, vx + vw * frac, cy, 7, 0, 2 * M_PI);
        setRgba(cr, pal.text); cairo_fill(cr);
        volBarX = vx; volBarW = vw;
        addHit(vx - 6, cy - 14, vw + 12, 28, HK_VOL);
        char vb[16]; snprintf(vb, sizeof vb, "%d%%", volume);
        drawText(cr, ui, vx, cy + 9, vw, 18, vb, 11, 400, pal.muted, Align::Center);
    }
    double bottom = std::max({cy + playR, pillY + pillH / 2, custY + pillH / 2});
    return bottom - y;
}

void App::drawPlaylist(cairo_t* cr, double x, double y, double w, double h, const Palette& pal) {
    rebuildVisible();
    double headH = 34;
    drawText(cr, ui, x + 2, y, std::min(340.0, w * 0.45), headH,
             "Library" + (visibleIdx.empty() ? std::string() : " (" + std::to_string(visibleIdx.size()) + ")"),
             16, 700, pal.text);
    if (showStarredOnly) {
        double fw = 92;
        rr(cr, x + w - fw - 52, y + 4, fw, 24, rad(12));
        setRgba(cr, pal.accent2, 0.28); cairo_fill(cr);
        drawText(cr, ui, x + w - fw - 52, y + 4, fw, 24, "★ Starred", 12, 700, pal.accent2, Align::Center);
        addHit(x + w - fw - 52, y + 4, fw, 24, HK_FILTER);
    }
    std::string range;
    if (!visibleIdx.empty())
        range = std::to_string(scrollOff + 1) + "-" + std::to_string(std::min((int)visibleIdx.size(), scrollOff + 999)) + "/" + std::to_string(visibleIdx.size());
    drawText(cr, ui, x + w - 160, y, showStarredOnly ? 100 : 150, headH, range, 12, 400, pal.muted, Align::Right);

    double rowsY = y + headH + 4;
    double rowsH = h - headH - 4;
    double rowH = std::max(28.0, 36 * ui.font_scale);
    int rowsFit = std::max(1, (int)(rowsH / rowH));
    int vp = visPosOf(sel);
    if (vp >= 0) {
        if (vp < scrollOff) scrollOff = vp;
        else if (vp >= scrollOff + rowsFit) scrollOff = vp - rowsFit + 1;
    }
    scrollOff = std::clamp(scrollOff, 0, std::max(0, (int)visibleIdx.size() - 1));
    int rowsToShow = std::min(rowsFit, (int)visibleIdx.size() - scrollOff);

    cairo_save(cr);
    rr(cr, x, rowsY - 2, w, rowsH + 4, ui.corner_radius * 0.7);
    cairo_clip(cr);
    if (visibleIdx.empty()) {
        drawText(cr, ui, x, rowsY + rowsH / 2 - 20, w, 40,
                 files.empty() ? "No tracks yet — press a to add a folder" : "No matches",
                 15, 400, pal.muted, Align::Center);
    }
    for (int ri = 0; ri < rowsToShow; ri++) {
        int i = visibleIdx[scrollOff + ri];
        double ry = rowsY + ri * rowH;
        bool isSel = i == sel;
        bool isCur = i == player.currentIndex();
        if (isSel) {
            rr(cr, x + 2, ry + 2, w - 4, rowH - 4, rad(9));
            setRgba(cr, pal.surface2, isCur ? 1.0 : 0.85); cairo_fill(cr);
            rr(cr, x + 2, ry + 5, 3.5, rowH - 10, 2);
            setRgba(cr, pal.accent); cairo_fill(cr);
        }
        bool star = starred.count(files[i]) > 0;
        double tx = x + 14;
        if (star) {
            drawText(cr, ui, tx, ry, 20, rowH, "★", 14, 400, pal.accent2, Align::Left);
            tx += 20;
        }
        if (isCur) {
            drawText(cr, ui, tx, ry, 20, rowH, "♪", 15, 700, pal.accent, Align::Left);
            tx += 20;
        }
        std::string name = stripExt(files[i]);
        if (isVideo(fs::path(files[i]).extension().string())) name = "\u25b6 " + name;
        drawText(cr, ui, tx, ry, w - (tx - x) - 14, rowH, name, 14.5,
                 (isCur || isSel) ? 700 : 400, isCur ? pal.accent : (isSel ? pal.text : pal.muted));
        addHit(x + 2, ry + 2, w - 4, rowH - 4, HK_ROW, i);
    }
    cairo_restore(cr);

    // scrollbar
    if ((int)visibleIdx.size() > rowsFit) {
        double trackH = rowsH;
        double thumbH = std::max(24.0, trackH * rowsFit / visibleIdx.size());
        double thumbY = rowsY + (trackH - thumbH) * (double)scrollOff /
                        std::max(1, (int)visibleIdx.size() - rowsFit);
        rr(cr, x + w - 7, thumbY, 4, thumbH, 2);
        setRgba(cr, pal.muted, 0.55); cairo_fill(cr);
    }
}

void App::drawCleanLayout(cairo_t* cr, int w, int h, const Palette& pal) {
    double ZS = std::clamp(ui.font_scale, 1.0, 1.6);
    double fsW = std::max(1.0, ui.font_scale);
    double m = 20 * ZS;
    double toolbarH = 54 * ZS;
    double barH = 92 * ZS;

    // ── Toolbar ──
    drawText(cr, ui, m, 0, 96 * fsW, toolbarH, "Mozart", 16, 700, pal.text);
    if (!files.empty())
        drawText(cr, ui, m + 100 * fsW, 0, 160 * fsW, toolbarH,
                 std::to_string(visibleIdx.size()) + " tracks", 12.5, 400, pal.muted);

    double styleW = 78 * fsW;
    double styleX = w - m - styleW;
    rr(cr, styleX, (toolbarH - 32 * ZS) / 2, styleW, 32 * ZS, rad(16 * ZS));
    setRgba(cr, pal.surface2); cairo_fill(cr);
    drawText(cr, ui, styleX, (toolbarH - 32 * ZS) / 2, styleW, 32 * ZS, "Style", 13, 600,
             pal.text, Align::Center);
    addHit(styleX, (toolbarH - 32 * ZS) / 2, styleW, 32 * ZS, HK_CUSTOMIZE);

    double searchW = std::clamp(w * 0.30, 150 * fsW, 300 * fsW);
    double searchX = styleX - 12 * ZS - searchW;
    rr(cr, searchX, (toolbarH - 32 * ZS) / 2, searchW, 32 * ZS, rad(16 * ZS));
    setRgba(cr, pal.surface2); cairo_fill(cr);
    std::string searchText;
    if (searchMode) searchText = "/" + searchQuery + "▌";
    else if (!searchQuery.empty()) searchText = "/" + searchQuery;
    else searchText = "Search";
    drawText(cr, ui, searchX + 12, (toolbarH - 32 * ZS) / 2, searchW - 24, 32 * ZS,
             searchText, 13, 400,
             (searchMode || !searchQuery.empty()) ? pal.text : pal.muted);
    addHit(searchX, (toolbarH - 32 * ZS) / 2, searchW, 32 * ZS, HK_SEARCH);

    double chipW = 96 * fsW;
    double chipX = searchX - 10 * ZS - chipW;
    if (chipX > m + 180 * fsW) {
        rr(cr, chipX, (toolbarH - 32 * ZS) / 2, chipW, 32 * ZS, rad(16 * ZS));
        if (showStarredOnly) { setRgba(cr, pal.accent2, 0.25); cairo_fill(cr); }
        else { setRgba(cr, pal.surface2); cairo_fill(cr); }
        drawText(cr, ui, chipX, (toolbarH - 32 * ZS) / 2, chipW, 32 * ZS,
                 showStarredOnly ? "★ Starred" : "☆ Starred", 12.5, 600,
                 showStarredOnly ? pal.accent2 : pal.muted, Align::Center);
        addHit(chipX, (toolbarH - 32 * ZS) / 2, chipW, 32 * ZS, HK_FILTER);
    }
    setRgba(cr, pal.border, 0.55);
    cairo_rectangle(cr, 0, toolbarH - 1, w, 1);
    cairo_fill(cr);

    // ── Playlist table ──
    rebuildVisible();
    double tableY = toolbarH + 12 * ZS;
    double tableH = h - barH - tableY - 12 * ZS;
    double headerH = 26 * ZS;
    double rowH = 52 * ZS;
    double thumbS = 38 * ZS;
    double timeW = 58 * ZS;
    double timeX = w - m - timeW;
    double titleX = m + 6 + thumbS + 14 * ZS;
    bool showAlbum = w > 820;
    double albumW = showAlbum ? std::clamp((timeX - titleX) * 0.32, 120.0, 240.0) : 0;
    double albumX = timeX - albumW - 16 * ZS;
    double titleW = (showAlbum ? albumX : timeX) - titleX - 12 * ZS;

    drawText(cr, ui, titleX, tableY, 120, headerH, "TITLE", 10.5, 700, pal.muted);
    if (showAlbum)
        drawText(cr, ui, albumX, tableY, albumW, headerH, "ALBUM", 10.5, 700, pal.muted);
    drawText(cr, ui, timeX, tableY, timeW, headerH, "TIME", 10.5, 700, pal.muted, Align::Right);
    setRgba(cr, pal.border, 0.4);
    cairo_rectangle(cr, m, tableY + headerH, w - 2 * m, 1);
    cairo_fill(cr);

    double rowsY = tableY + headerH + 6 * ZS;
    double rowsH = std::max(0.0, tableH - headerH - 6 * ZS);
    int rowsFit = std::max(1, (int)(rowsH / rowH));
    int vp = visPosOf(sel);
    if (vp >= 0) {
        if (vp < scrollOff) scrollOff = vp;
        else if (vp >= scrollOff + rowsFit) scrollOff = vp - rowsFit + 1;
    }
    scrollOff = std::clamp(scrollOff, 0, std::max(0, (int)visibleIdx.size() - 1));
    int rowsToShow = std::min(rowsFit, (int)visibleIdx.size() - scrollOff);

    cairo_save(cr);
    cairo_rectangle(cr, 0, rowsY - 2, w, rowsH + 4);
    cairo_clip(cr);
    if (visibleIdx.empty()) {
        drawText(cr, ui, m, rowsY + rowsH / 2 - 20, w - 2 * m, 40,
                 files.empty() ? "No tracks yet — press a to add a folder" : "No matches",
                 15, 400, pal.muted, Align::Center);
    }
    for (int ri = 0; ri < rowsToShow; ri++) {
        int i = visibleIdx[scrollOff + ri];
        const std::string& path = files[i];
        TrackMeta tm = metaFor(path);
        double ry = rowsY + ri * rowH;
        bool isSel = i == sel;
        bool isCur = i == player.currentIndex();
        if (isSel) {
            rr(cr, m - 8 * ZS, ry + 2, w - 2 * m + 16 * ZS, rowH - 4, rad(8 * ZS));
            setRgba(cr, pal.surface2, 0.9); cairo_fill(cr);
            if (isCur) {
                rr(cr, m - 8 * ZS, ry + 6, 3.5, rowH - 12, rad(2));
                setRgba(cr, pal.accent); cairo_fill(cr);
            }
        }
        // thumbnail
        double tx = m + 6;
        double ty = ry + (rowH - thumbS) / 2;
        GdkPixbuf* thumb = nullptr;
        auto tit = thumbs.find(path);
        if (tit != thumbs.end()) thumb = tit->second;
        else if (tm.done && !tm.artwork.empty()) {
            GError* err = nullptr;
            thumb = gdk_pixbuf_new_from_file_at_scale(tm.artwork.c_str(), 96, 96, TRUE, &err);
            if (err) g_error_free(err);
            thumbs[path] = thumb;
        }
        cairo_save(cr);
        rr(cr, tx, ty, thumbS, thumbS, rad(6 * ZS));
        cairo_clip(cr);
        if (thumb) {
            paintPixbufCover(cr, thumb, tx, ty, thumbS, thumbS);
        } else {
            setRgba(cr, pal.surface2);
            cairo_paint(cr);
            drawText(cr, ui, tx, ty, thumbS, thumbS,
                     initialsOf(tm.artist, tm.title.empty() ? stripExt(path) : tm.title),
                     12, 700, pal.muted, Align::Center);
        }
        cairo_restore(cr);

        double ix = titleX;
        if (starred.count(path)) {
            drawText(cr, ui, ix, ry, 18 * ZS, rowH, "★", 13, 400, pal.accent2);
            ix += 18 * ZS;
        }
        if (isCur) {
            drawText(cr, ui, ix, ry, 18 * ZS, rowH, "♪", 14, 700, pal.accent);
            ix += 18 * ZS;
        }
        if (isVideo(fs::path(path).extension().string())) {
            drawText(cr, ui, ix, ry, 18 * ZS, rowH, "\u25b6", 11, 400, pal.accent2);
            ix += 18 * ZS;
        }
        std::string title = tm.title.empty() ? stripExt(path) : tm.title;
        drawText(cr, ui, ix, ry + 5 * ZS, titleW - (ix - titleX), 22 * ZS, title, 14.5,
                 isCur ? 700 : 400, isCur ? pal.accent : pal.text);
        std::string sub = tm.artist;
        if (tm.done && !tm.hasAudio && isVideo(fs::path(path).extension().string()))
            sub += std::string(sub.empty() ? "" : " \xc2\xb7 ") + "no audio";
        if (!sub.empty())
            drawText(cr, ui, ix, ry + 27 * ZS, titleW - (ix - titleX), 18 * ZS, sub, 12, 400, pal.muted);
        if (showAlbum && !tm.album.empty())
            drawText(cr, ui, albumX, ry, albumW, rowH, tm.album, 13, 400, pal.muted);

        std::string durStr;
        if (tm.durationMs > 0) durStr = fmtTime(tm.durationMs);
        else if (isCur && player.duration() > 0) durStr = fmtTime(player.duration());
        if (!durStr.empty())
            drawText(cr, ui, timeX, ry, timeW, rowH, durStr, 12.5, 400, pal.muted, Align::Right);
        addHit(m - 8 * ZS, ry + 2, w - 2 * m + 16 * ZS, rowH - 4, HK_ROW, i);
    }
    cairo_restore(cr);

    if ((int)visibleIdx.size() > rowsFit) {
        double thumbH = std::max(24.0, rowsH * rowsFit / visibleIdx.size());
        double thumbY = rowsY + (rowsH - thumbH) * (double)scrollOff /
                        std::max(1, (int)visibleIdx.size() - rowsFit);
        rr(cr, w - m - 2, thumbY, 4, thumbH, rad(2));
        setRgba(cr, pal.muted, 0.55); cairo_fill(cr);
    }

    // ── Now-playing bar ──
    double barY = h - barH;
    setRgba(cr, pal.surface);
    cairo_rectangle(cr, 0, barY, w, barH);
    cairo_fill(cr);
    setRgba(cr, pal.border, 0.7);
    cairo_rectangle(cr, 0, barY, w, 1);
    cairo_fill(cr);

    double artS = 60 * ZS;
    double infoX = m;
    if (ui.show_art) {
        drawArt(cr, m, barY + (barH - artS) / 2, artS, artS, pal, true);
        infoX = m + artS + 14 * ZS;
    }
    std::string ctitle = player.currentTitle();
    if (ctitle.empty() && player.currentIndex() >= 0 && player.currentIndex() < (int)files.size())
        ctitle = stripExt(files[player.currentIndex()]);
    std::string cartist = player.currentArtist();
    if (cartist.empty()) cartist = "Unknown artist";
    std::string csub = cartist;
    if (!player.currentAlbum().empty()) csub += " · " + player.currentAlbum();
    if (player.currentIndex() >= 0 && player.currentIndex() < (int)files.size() &&
        isVideo(fs::path(files[player.currentIndex()]).extension().string()))
        csub += " · Video";
    double infoW = 220 * fsW;
    drawText(cr, ui, infoX, barY + 16 * ZS, infoW, 24 * ZS,
             ctitle.empty() ? "No track" : ctitle, 15, 700, pal.text);
    drawText(cr, ui, infoX, barY + 42 * ZS, infoW, 20 * ZS, csub, 12.5, 400, pal.muted);

    // centre: seek + transport
    double seekW = std::min(460.0, w * 0.32);
    double seekX = (w - seekW) / 2;
    double seekY = barY + 15 * ZS;
    {
        int64_t pos = player.position(), dur = player.duration();
        double frac = dur > 0 ? std::clamp((double)pos / dur, 0.0, 1.0) : 0;
        rr(cr, seekX, seekY, seekW, 5, rad(3));
        setRgba(cr, pal.surface2); cairo_fill(cr);
        if (frac > 0.005) {
            rr(cr, seekX, seekY, seekW * frac, 5, rad(3));
            setRgba(cr, pal.accent); cairo_fill(cr);
        }
        cairo_arc(cr, seekX + seekW * frac, seekY + 2.5, 5.5 * ZS, 0, 2 * M_PI);
        setRgba(cr, pal.text); cairo_fill(cr);
        drawText(cr, ui, seekX, seekY + 7, 70, 16, fmtTime(pos), 11, 400, pal.muted);
        drawText(cr, ui, seekX + seekW - 70, seekY + 7, 70, 16, fmtTime(dur), 11, 400,
                 pal.muted, Align::Right);
        seekBarX = seekX; seekBarW = seekW;
        addHit(seekX, seekY - 8, seekW, 20, HK_SEEK);
    }
    double ccx = seekX + seekW / 2;
    double ccy = barY + barH - 22 * ZS;
    double tg = 44 * ZS;
    drawTransportGlyph(cr, ccx - tg, ccy, 15 * ZS, false, 0, pal.text);
    addHit(ccx - tg - 16 * ZS, ccy - 16 * ZS, 32 * ZS, 32 * ZS, HK_PREV);
    circleBtn(cr, ccx, ccy, 19 * ZS, true, pal.accent, pal.accent, ui.corner_radius);
    drawTransportGlyph(cr, ccx, ccy, 18 * ZS, player.isPlaying(), 1, {1, 1, 1, 1});
    addHit(ccx - 20 * ZS, ccy - 20 * ZS, 40 * ZS, 40 * ZS, HK_PLAY);
    drawTransportGlyph(cr, ccx + tg, ccy, 15 * ZS, false, 2, pal.text);
    addHit(ccx + tg - 16 * ZS, ccy - 16 * ZS, 32 * ZS, 32 * ZS, HK_NEXT);

    // right cluster: ghost toggles + volume
    double rx = w - m;
    double volW = std::min(120.0, 110 * fsW);
    double volX = rx - volW;
    double volY = barY + barH - 30 * ZS;
    drawText(cr, ui, volX - 36 * fsW, volY - 9 * ZS, 32 * fsW, 18 * ZS, "Vol", 12, 400,
             pal.muted, Align::Right);
    rr(cr, volX, volY, volW, 5, rad(3));
    setRgba(cr, pal.surface2); cairo_fill(cr);
    double vfrac = std::clamp(volume / 100.0, 0.0, 1.0);
    if (vfrac > 0.01) {
        rr(cr, volX, volY, volW * vfrac, 5, rad(3));
        setRgba(cr, pal.accent); cairo_fill(cr);
    }
    cairo_arc(cr, volX + volW * vfrac, volY + 2.5, 6 * ZS, 0, 2 * M_PI);
    setRgba(cr, pal.text); cairo_fill(cr);
    volBarX = volX; volBarW = volW;
    addHit(volX - 4, volY - 10 * ZS, volW + 8, 24 * ZS, HK_VOL);

    auto ghostBtn = [&](const char* label, double bw, bool active, int kind, const Rgba& acol) {
        double bx = rx - bw;
        if (active) {
            rr(cr, bx, barY + 14 * ZS, bw, 28 * ZS, rad(14 * ZS));
            setRgba(cr, acol, 0.22); cairo_fill(cr);
        }
        drawText(cr, ui, bx, barY + 14 * ZS, bw, 28 * ZS, label, 12.5, active ? 700 : 400,
                 active ? acol : pal.muted, Align::Center);
        addHit(bx, barY + 14 * ZS, bw, 28 * ZS, kind);
        rx = bx - 8 * ZS;
    };
    bool curStar = player.currentIndex() >= 0 && player.currentIndex() < (int)files.size() &&
                   starred.count(files[player.currentIndex()]);
    ghostBtn(curStar ? "★ Star" : "☆ Star", 62 * fsW, curStar, HK_STAR, pal.accent2);
    // Shuffle/Repeat only when they fit between the seek bar and Star.
    if (rx - (76 + 68) * fsW - 8 * ZS > seekX + seekW + 12 * ZS) {
        ghostBtn(repeat == 1 ? "Rep 1" : "Repeat", 68 * fsW, repeat != 0, HK_REPEAT, pal.accent2);
        ghostBtn("Shuffle", 76 * fsW, shuffle, HK_SHUFFLE, pal.accent);
    }
}

void App::drawSettings(cairo_t* cr, int w, int h, const Palette& pal) {
    cairo_set_source_rgba(cr, 0, 0, 0, 0.55);
    cairo_paint(cr);
    UiConfig pui = ui;
    pui.font_scale = std::min(ui.font_scale, 1.3);
    double pw = std::min(560.0, w - 32.0), ph = std::min(380.0, h - 32.0);
    double x = (w - pw) / 2, y = (h - ph) / 2;
    rr(cr, x, y, pw, ph, rad(ui.corner_radius + 4));
    setRgba(cr, pal.surface); cairo_fill(cr);
    rr(cr, x, y, pw, ph, rad(ui.corner_radius + 4));
    setRgba(cr, pal.border); cairo_set_line_width(cr, 1); cairo_stroke(cr);

    drawText(cr, pui, x + 24, y + 14, pw - 48, 32, "Appearance", 21, 700, pal.text);
    drawText(cr, pui, x + 24, y + 44, pw - 48, 22,
             "Colours live in ~/.config/mozart/config \xc2\xb7 opacity is your compositor's job",
             12.5, 400, pal.muted);

    static const char* labels[] = {"Layout", "Zoom (accessibility)", "Corner radius",
                                   "Artwork pane", "Visualiser bars", "Rounded artwork"};
    double ry = y + 84;
    double rowH = 36;
    for (int i = 0; i < 6; i++) {
        if (settingsSel == i) {
            rr(cr, x + 14, ry - 2, pw - 28, rowH, rad(12));
            setRgba(cr, pal.surface2); cairo_fill(cr);
        }
        drawText(cr, pui, x + 26, ry, pw * 0.42, rowH, labels[i], 14.5,
                 settingsSel == i ? 700 : 400, settingsSel == i ? pal.text : pal.muted);
        std::string val = settingValue(i);
        drawText(cr, pui, x + pw * 0.46, ry, pw * 0.5 - 26, rowH,
                 settingsSel == i ? "<  " + val + "  >" : val, 14,
                 settingsSel == i ? 700 : 400, pal.accent, Align::Right);
        addHit(x + 14, ry - 2, pw - 28, rowH, HK_SETROW, i);
        ry += rowH;
    }

    double by = y + ph - 58;
    auto btn = [&](double bx, const char* label, int kind) {
        rr(cr, bx, by, 104, 36, rad(18));
        setRgba(cr, pal.surface2); cairo_fill(cr);
        drawText(cr, pui, bx, by, 104, 36, label, 13.5, 700, pal.text, Align::Center);
        addHit(bx, by, 104, 36, kind);
    };
    btn(x + pw - 232, "Reset", HK_SETROW);
    hits.back().index = 100;  // Reset sentinel (handled in handleClick)
    btn(x + pw - 116, "Done", HK_HELP);
    drawText(cr, pui, x + 24, by, pw - 240, 36, "\xe2\x86\x91\xe2\x86\x93 navigate \xc2\xb7 \xe2\x86\x90\xe2\x86\x92 change \xc2\xb7 Esc close",
             12, 400, pal.muted);
}

void App::drawHelp(cairo_t* cr, int w, int h, const Palette& pal) {
    cairo_set_source_rgba(cr, 0, 0, 0, 0.55);
    cairo_paint(cr);
    UiConfig pui = ui;
    pui.font_scale = std::min(ui.font_scale, 1.3);
    static const std::pair<const char*, const char*> rows[] = {
        {"Space", "Play / pause"}, {"Enter", "Play selected track"},
        {"n / p", "Next / previous"}, {"j / k · ↑↓", "Move in playlist"},
        {"Click row", "Select, click again to play"},
        {"Drag bar", "Seek · drag volume"}, {"Wheel", "Scroll playlist"},
        {"s / r", "Shuffle / repeat"}, {"+ / −", "Volume"},
        {"f / *", "Star track"}, {"Tab", "Starred only"},
        {"/", "Search"}, {"a", "Add directory"}, {"d", "Remove from library"},
        {",", "Appearance settings"}, {"Ctrl + / -", "Zoom UI (Ctrl+wheel too)"},
        {"?", "This help"}, {"q", "Quit"},
    };
    double pw = 380, ph = 92 + 18 * 27;
    double x = (w - pw) / 2, y = std::max(10.0, (h - ph) / 2);
    rr(cr, x, y, pw, ph, rad(ui.corner_radius + 4));
    setRgba(cr, pal.surface); cairo_fill(cr);
    rr(cr, x, y, pw, ph, rad(ui.corner_radius + 4));
    setRgba(cr, pal.border); cairo_set_line_width(cr, 1); cairo_stroke(cr);
    drawText(cr, pui, x + 24, y + 14, pw - 48, 30, "Keyboard & mouse", 19, 700, pal.text);
    double ry = y + 56;
    for (auto& r : rows) {
        drawText(cr, pui, x + 24, ry, 130, 24, r.first, 13.5, 700, pal.accent);
        drawText(cr, pui, x + 160, ry, pw - 184, 24, r.second, 13.5, 400, pal.text);
        ry += 27;
    }
    drawText(cr, pui, x + 24, ry + 2, pw - 48, 24, "Esc / ? to close", 12, 400, pal.muted, Align::Center);
    addHit(x, y, pw, ph, HK_HELP);
}

void App::draw(cairo_t* cr, int w, int h) {
    hits.clear();
    Palette pal = ui.palette();
    rebuildVisible();

    const double ZS = std::clamp(ui.font_scale, 1.0, 1.6);
    const double m = 18 * ZS;
    std::string layout = ui.layout;
    if (w < 640 && layout != "clean") layout = "compact";
    else if (layout == "sidebar" && w < 780) layout = "top";

    if (layout == "clean") {
        setRgba(cr, pal.bg);
        cairo_paint(cr);
    } else {
        cairo_pattern_t* bg = cairo_pattern_create_linear(0, 0, 0, h);
        cairo_pattern_add_color_stop_rgba(bg, 0, pal.bg.r, pal.bg.g, pal.bg.b, 1);
        cairo_pattern_add_color_stop_rgba(bg, 1, pal.surface.r, pal.surface.g, pal.surface.b, 1);
        cairo_set_source(cr, bg);
        cairo_paint(cr);
        cairo_pattern_destroy(bg);
    }

    auto drawProgress = [&](double x, double y, double bw) {
        int64_t pos = player.position(), dur = player.duration();
        double frac = dur > 0 ? std::clamp((double)pos / dur, 0.0, 1.0) : 0;
        rr(cr, x, y, bw, 6, rad(3));
        setRgba(cr, pal.surface2); cairo_fill(cr);
        if (frac > 0.005) {
            rr(cr, x, y, bw * frac, 6, rad(3));
            setRgba(cr, pal.accent); cairo_fill(cr);
        }
        cairo_arc(cr, x + bw * frac, y + 3, 6, 0, 2 * M_PI);
        setRgba(cr, pal.text); cairo_fill(cr);
        drawText(cr, ui, x, y + 10, 80, 20, fmtTime(pos), 12, 400, pal.muted);
        drawText(cr, ui, x + bw - 80, y + 10, 80, 20, fmtTime(dur), 12, 400, pal.muted, Align::Right);
        seekBarX = x; seekBarW = bw;
        addHit(x, y - 8, bw, 22, HK_SEEK);
        return 30.0;
    };

    std::string title = player.currentTitle();
    if (title.empty() && player.currentIndex() >= 0 && player.currentIndex() < (int)files.size())
        title = stripExt(files[player.currentIndex()]);
    std::string artist = player.currentArtist().empty() ? "Unknown artist" : player.currentArtist();
    std::string sub;
    if (!player.currentAlbum().empty()) sub = player.currentAlbum();
    if (!player.currentDate().empty()) sub += (sub.empty() ? "" : " · ") + player.currentDate();
    if (!player.currentGenre().empty()) sub += (sub.empty() ? "" : " · ") + player.currentGenre();

    auto drawInfo = [&](double x, double y, double iw, bool center) {
        Align al = center ? Align::Center : Align::Left;
        double iy = y;
        double fs = ui.font_scale;
        drawText(cr, ui, x, iy, iw, 34 * fs, title.empty() ? "No track" : title, 21, 700, pal.text, al);
        iy += 36 * fs;
        drawText(cr, ui, x, iy, iw, 24 * fs, artist, 15.5, 400, pal.accent, al);
        iy += 26 * fs;
        if (!sub.empty()) drawText(cr, ui, x, iy, iw, 22 * fs, sub, 13, 400, pal.muted, al);
        return iy + (sub.empty() ? 6 : 28 * fs) - y;
    };

    if (layout == "sidebar") {
        double colW = std::clamp(w * 0.34, 250.0, 350.0);
        double artH = std::min(colW * 0.86, h * 0.42 / std::max(1.0, ui.font_scale * 0.8));
        if (ui.show_art) {
            drawArt(cr, m, m, colW, artH, pal);
        }
        double iy = m + (ui.show_art ? artH + 16 : 0);
        double used = drawInfo(m, iy, colW, false);
        iy += used + 6;
        if (ui.show_visualizer && ui.font_scale <= 1.6) {
            drawVisualizer(cr, m, iy, colW, 44, pal, player.isPlaying(), ui.corner_radius);
            iy += 56;
        }
        iy += 8;
        drawProgress(m, iy, colW);
        iy += 40;
        drawControls(cr, m, iy, colW, pal, false);

        double px = m + colW + 20;
        drawPlaylist(cr, px, m, w - px - m, h - 2 * m, pal);
    } else if (layout == "top") {
        double headH = 132 * ZS;
        if (ui.show_art) drawArt(cr, m, m, headH - 16, headH - 16, pal);
        double ix = m + (ui.show_art ? headH : 0);
        double iw = w - ix - m - (ui.show_visualizer ? w * 0.26 + 16 : 0);
        drawInfo(ix, m + 16, iw, false);
        if (ui.show_visualizer)
            drawVisualizer(cr, w - m - w * 0.26, m + 18, w * 0.26, 56, pal, player.isPlaying(), ui.corner_radius);
        double py = m + headH + 2;
        drawProgress(m, py, w - 2 * m);
        py += 38;
        double controlsH = drawControls(cr, m, py, w - 2 * m, pal, false);
        double plY = py + controlsH + 10 * ZS;
        drawPlaylist(cr, m, plY, w - 2 * m, h - plY - m, pal);
    } else if (layout == "focus") {
        double colW = std::min(w - 2 * m, 500.0);
        double cx0 = (w - colW) / 2;
        double artS = std::min({colW, 250.0, h * 0.30});
        if (ui.show_art) drawArt(cr, cx0 + (colW - artS) / 2, m, artS, artS, pal);
        double iy = m + (ui.show_art ? artS + 14 : 0);
        iy += drawInfo(cx0, iy, colW, true) + 4;
        if (ui.show_visualizer) { drawVisualizer(cr, cx0, iy, colW, 32, pal, player.isPlaying(), ui.corner_radius); iy += 44; }
        drawProgress(cx0, iy, colW);
        iy += 40;
        double controlsH = drawControls(cr, cx0, iy, colW, pal, false);
        double plY = iy + controlsH + 10 * ZS;
        drawPlaylist(cr, cx0, plY, colW, h - plY - m, pal);
    } else if (layout == "clean") {
        drawCleanLayout(cr, w, h, pal);
    } else { // compact
        double headH = 60 * ZS;
        if (ui.show_art) drawArt(cr, m, m, headH - 16, headH - 16, pal);
        double ix = m + (ui.show_art ? headH : 0);
        drawText(cr, ui, ix, m + 2, w - ix - m - 170, 26, title.empty() ? "No track" : title,
                 16, 700, pal.text);
        drawText(cr, ui, ix, m + 27, w - ix - m - 170, 20, artist, 13, 400, pal.muted);
        double barH = 96 * ZS;
        double plY = m + headH + 6;
        drawPlaylist(cr, m, plY, w - 2 * m, h - plY - barH - m, pal);
        double by = h - m - barH;
        rr(cr, m, by, w - 2 * m, barH, ui.corner_radius);
        setRgba(cr, pal.surface); cairo_fill(cr);
        rr(cr, m, by, w - 2 * m, barH, ui.corner_radius);
        setRgba(cr, pal.border); cairo_set_line_width(cr, 1); cairo_stroke(cr);
        drawProgress(m + 16, by + 12, w - 2 * m - 32);
        drawControls(cr, m + 16, by + 44, w - 2 * m - 32, pal, true);
    }

    // status toast / search / add-directory pill
    std::string pill;
    if (inputMode) pill = "Add directory:  " + inputBuffer;
    else if (searchMode) pill = "/" + searchQuery;
    else if (std::chrono::steady_clock::now() < statusUntil) pill = status;
    if (!pill.empty()) {
        double pw2 = std::min((double)w - 16, 16 + (double)pill.size() * 9.5 * ui.font_scale + 32);
        double px2 = (w - pw2) / 2, py2 = h - 64;
        rr(cr, px2, py2, pw2, 38, rad(19));
        setRgba(cr, pal.surface2, 0.96); cairo_fill(cr);
        rr(cr, px2, py2, pw2, 38, rad(19));
        setRgba(cr, pal.border); cairo_set_line_width(cr, 1); cairo_stroke(cr);
        drawText(cr, ui, px2 + 16, py2, pw2 - 32, 38, pill, 13.5, 400,
                 (inputMode || searchMode) ? pal.text : pal.accent, Align::Center);
    }

    if (showSettings) drawSettings(cr, w, h, pal);
    else if (showHelp) drawHelp(cr, w, h, pal);
}

bool App::handleKey(uint32_t sym, const std::string& utf8, bool ctrl) {
    // Accessibility zoom works in every mode.
    if (ctrl && (sym == XKB_KEY_plus || sym == XKB_KEY_equal || sym == XKB_KEY_KP_Add)) {
        zoomBy(+1);
        return true;
    }
    if (ctrl && (sym == XKB_KEY_minus || sym == XKB_KEY_KP_Subtract)) {
        zoomBy(-1);
        return true;
    }
    if (ctrl && sym == XKB_KEY_0) {
        ui.font_scale = 1.0;
        saveUiConfig(ui);
        toast("Zoom 100%");
        return true;
    }
    auto seekBy = [&](int64_t delta) {
        if (player.songCount() == 0) return;
        player.seekTo(std::max<int64_t>(0, player.position() + delta));
    };

    if (showSettings) {
        if (sym == XKB_KEY_Escape || sym == XKB_KEY_comma) showSettings = false;
        else if (sym == XKB_KEY_Up || sym == XKB_KEY_k)
            settingsSel = (settingsSel + 5) % 6;
        else if (sym == XKB_KEY_Down || sym == XKB_KEY_j)
            settingsSel = (settingsSel + 1) % 6;
        else if (sym == XKB_KEY_Left || sym == XKB_KEY_h) applySetting(settingsSel, -1);
        else if (sym == XKB_KEY_Right || sym == XKB_KEY_l) applySetting(settingsSel, +1);
        else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) applySetting(settingsSel, +1);
        return true;
    }
    if (showHelp) {
        if (sym == XKB_KEY_Escape || sym == XKB_KEY_question) showHelp = false;
        return true;
    }
    if (inputMode) {
        if (sym == XKB_KEY_Escape) { inputMode = false; inputBuffer.clear(); }
        else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
            inputMode = false;
            std::string p = inputBuffer;
            inputBuffer.clear();
            if (!p.empty()) {
                if (p[0] == '~') {
                    const char* home = getenv("HOME");
                    if (home) p = std::string(home) + p.substr(1);
                }
                std::error_code ec;
                auto abs = fs::absolute(p, ec);
                if (!ec) p = abs.string();
                if (fs::is_directory(p)) {
                    int before = (int)files.size();
                    scanDir(p, files);
                    std::sort(files.begin(), files.end());
                    if ((int)files.size() > before) {
                        player.setFiles(files);
                        clampSel();
                        startMetaScan();
                        toast("Added folder");
                    } else toast("No new audio files");
                } else toast("Not a directory");
            }
        } else if (sym == XKB_KEY_BackSpace) {
            if (!inputBuffer.empty()) inputBuffer.pop_back();
        } else if (!utf8.empty()) inputBuffer += utf8;
        return true;
    }
    if (searchMode) {
        if (sym == XKB_KEY_Escape) { searchMode = false; searchQuery.clear(); }
        else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) searchMode = false;
        else if (sym == XKB_KEY_BackSpace) {
            if (!searchQuery.empty()) searchQuery.pop_back();
        } else if (!utf8.empty()) searchQuery += utf8;
        clampSel();
        return true;
    }

    if (sym == XKB_KEY_q) return false;
    if (sym == XKB_KEY_question) { showHelp = true; return true; }
    if (sym == XKB_KEY_comma) { showSettings = true; settingsSel = 0; return true; }
    if (sym == XKB_KEY_space) { if (player.songCount() > 0) player.toggle(); return true; }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { playSelected(); return true; }
    if (sym == XKB_KEY_Down || sym == XKB_KEY_j) { moveSel(+1); return true; }
    if (sym == XKB_KEY_Up || sym == XKB_KEY_k) { moveSel(-1); return true; }
    if (sym == XKB_KEY_Page_Down) { moveSel(+10); return true; }
    if (sym == XKB_KEY_Page_Up) { moveSel(-10); return true; }
    if (sym == XKB_KEY_Home || sym == XKB_KEY_g) {
        rebuildVisible();
        if (!visibleIdx.empty()) sel = visibleIdx.front();
        return true;
    }
    if (sym == XKB_KEY_End || sym == XKB_KEY_G) {
        rebuildVisible();
        if (!visibleIdx.empty()) sel = visibleIdx.back();
        return true;
    }
    if (sym == XKB_KEY_Left) { seekBy(-5000); return true; }
    if (sym == XKB_KEY_Right) { seekBy(+5000); return true; }
    if (sym == XKB_KEY_n) { if (player.songCount()) player.next(); return true; }
    if (sym == XKB_KEY_p) { if (player.songCount()) player.prev(); return true; }
    if (sym == XKB_KEY_s) {
        shuffle = !shuffle; player.setShuffle(shuffle);
        toast(shuffle ? "Shuffle ON" : "Shuffle OFF");
        return true;
    }
    if (sym == XKB_KEY_r) {
        repeat = (repeat + 1) % 3; player.setRepeatMode(repeat);
        toast(repeat == 0 ? "Repeat OFF" : repeat == 1 ? "Repeat ONE" : "Repeat ALL");
        return true;
    }
    if (sym == XKB_KEY_plus || sym == XKB_KEY_equal) {
        volume = std::min(100, volume + 5); player.setVolume(volume);
        char b[32]; snprintf(b, sizeof b, "Volume %d%%", volume); toast(b);
        return true;
    }
    if (sym == XKB_KEY_minus) {
        volume = std::max(0, volume - 5); player.setVolume(volume);
        char b[32]; snprintf(b, sizeof b, "Volume %d%%", volume); toast(b);
        return true;
    }
    if (sym == XKB_KEY_a) { inputMode = true; inputBuffer.clear(); return true; }
    if (sym == XKB_KEY_d) {
        if (sel >= 0 && sel < (int)files.size()) {
            bool wasCur = sel == player.currentIndex();
            starred.erase(files[sel]);
            files.erase(files.begin() + sel);
            player.setFiles(files);
            if (wasCur && !files.empty()) {
                int nxt = std::min(sel, (int)files.size() - 1);
                player.playIndex(nxt);
                sel = nxt;
            } else clampSel();
            toast("Removed from library");
        }
        return true;
    }
    if (sym == XKB_KEY_f || sym == XKB_KEY_asterisk) {
        if (sel >= 0 && sel < (int)files.size()) {
            auto& path = files[sel];
            if (starred.count(path)) { starred.erase(path); toast("Unstarred"); }
            else { starred.insert(path); toast("Starred"); }
            saveStars(starred);
            clampSel();
        }
        return true;
    }
    if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) {
        showStarredOnly = !showStarredOnly;
        clampSel();
        toast(showStarredOnly ? "Starred only" : "All songs");
        return true;
    }
    if (sym == XKB_KEY_slash) { searchMode = true; searchQuery.clear(); return true; }
    if (sym == XKB_KEY_Escape) {
        statusUntil = std::chrono::steady_clock::now();
        return true;
    }
    return true;
}

void App::handleClick(double x, double y) {
    for (int i = (int)hits.size() - 1; i >= 0; i--) {
        const Hit& hit = hits[i];
        if (!hit.contains(x, y)) continue;
        switch (hit.kind) {
            case HK_HELP:
                if (showSettings) showSettings = false;
                else if (showHelp) showHelp = false;
                return;
            case HK_CUSTOMIZE: showSettings = true; settingsSel = 0; return;
            case HK_SETROW: {
                if (hit.index == 100) {
                    ui.layout = "clean"; ui.font_scale = 1.0; ui.corner_radius = 0;
                    ui.show_art = true; ui.show_visualizer = true; ui.rounded_art = false;
                    saveUiConfig(ui);
                    return;
                }
                settingsSel = hit.index;
                double mid = hit.x + hit.w / 2;
                applySetting(hit.index, x < mid ? -1 : +1);
                return;
            }
            case HK_ROW:
                if (sel == hit.index) playSelected();
                else sel = hit.index;
                return;
            case HK_PLAY: if (player.songCount()) player.toggle(); return;
            case HK_PREV: if (player.songCount()) player.prev(); return;
            case HK_NEXT: if (player.songCount()) player.next(); return;
            case HK_SHUFFLE:
                shuffle = !shuffle; player.setShuffle(shuffle);
                toast(shuffle ? "Shuffle ON" : "Shuffle OFF");
                return;
            case HK_REPEAT:
                repeat = (repeat + 1) % 3; player.setRepeatMode(repeat);
                toast(repeat == 0 ? "Repeat OFF" : repeat == 1 ? "Repeat ONE" : "Repeat ALL");
                return;
            case HK_STAR: {
                int cur = player.currentIndex();
                if (cur >= 0 && cur < (int)files.size()) {
                    if (starred.count(files[cur])) { starred.erase(files[cur]); toast("Unstarred"); }
                    else { starred.insert(files[cur]); toast("Starred"); }
                    saveStars(starred);
                }
                return;
            }
            case HK_FILTER:
                showStarredOnly = !showStarredOnly; clampSel();
                toast(showStarredOnly ? "Starred only" : "All songs");
                return;
            case HK_SEEK: {
                seeking = true;
                double f = std::clamp((x - seekBarX) / std::max(1.0, seekBarW), 0.0, 1.0);
                int64_t dur = player.duration();
                if (dur > 0) player.seekTo((int64_t)(f * dur));
                return;
            }
            case HK_VOL: {
                volDrag = true;
                double f = std::clamp((x - volBarX) / std::max(1.0, volBarW), 0.0, 1.0);
                volume = (int)lround(f * 100);
                player.setVolume(volume);
                return;
            }
            case HK_SEARCH: searchMode = true; return;
            default: return;
        }
    }
    if (showSettings) showSettings = false;
    else if (showHelp) showHelp = false;
}

// ── Wayland protocol plumbing ─────────────────────────────────────────

static App* g_app = nullptr;
static Client* g_client = nullptr;

static void setCursor(Client* c, const char* name) {
    if (!c || !c->pointer || !c->cursorTheme) return;
    if (c->cursorName == name) return;
    wl_cursor* cur = wl_cursor_theme_get_cursor(c->cursorTheme, (char*)name);
    if (!cur) cur = wl_cursor_theme_get_cursor(c->cursorTheme, (char*)"left_ptr");
    if (!cur) return;
    if (!cur->images || cur->image_count <= 0) return;
    wl_cursor_image* img = cur->images[0];
    if (!img) return;
    if (!c->cursorSurface) c->cursorSurface = wl_compositor_create_surface(c->comp);
    wl_pointer_set_cursor(c->pointer, c->lastSerial, c->cursorSurface,
                          img->hotspot_x, img->hotspot_y);
    wl_buffer* b = wl_cursor_image_get_buffer(img);
    if (b) {
        wl_surface_attach(c->cursorSurface, b, 0, 0);
        wl_surface_damage(c->cursorSurface, 0, 0, img->width, img->height);
        wl_surface_commit(c->cursorSurface);
    }
    c->cursorName = name;
}

static void hoverCursor(Client* c) {
    if (!g_app) return;
    bool clickable = false;
    for (int i = (int)g_app->hits.size() - 1; i >= 0; i--) {
        if (g_app->hits[i].contains(g_app->mouseX, g_app->mouseY)) { clickable = true; break; }
    }
    setCursor(c, clickable ? "pointer" : "default");
}

static void registryGlobal(void* data, wl_registry* reg, uint32_t name,
                           const char* iface, uint32_t ver) {
    Client* c = (Client*)data;
    auto bind = [&](const auto* ifacePtr, const char* want, uint32_t maxVer) {
        if (strcmp(iface, want) == 0)
            return (void*)wl_registry_bind(reg, name, ifacePtr, std::min(ver, maxVer));
        return (void*)nullptr;
    };
    if (void* p = bind(&wl_compositor_interface, "wl_compositor", 4)) c->comp = (wl_compositor*)p;
    else if (void* p = bind(&wl_shm_interface, "wl_shm", 1)) c->shm = (wl_shm*)p;
    else if (void* p = bind(&wl_seat_interface, "wl_seat", 5)) c->seat = (wl_seat*)p;
    else if (void* p = bind(&wl_output_interface, "wl_output", 2)) c->output = (wl_output*)p;
    else if (void* p = bind(&xdg_wm_base_interface, "xdg_wm_base", 6)) c->wm = (xdg_wm_base*)p;
}
static void registryRemove(void*, wl_registry*, uint32_t) {}
static const wl_registry_listener registryListener = {registryGlobal, registryRemove};

static void pointerEnter(void* data, wl_pointer*, uint32_t serial, wl_surface*,
                         wl_fixed_t x, wl_fixed_t y) {
    Client* c = (Client*)data;
    c->lastSerial = serial;
    if (g_app) { g_app->mouseX = wl_fixed_to_double(x); g_app->mouseY = wl_fixed_to_double(y); }
    c->cursorName.clear();
    setCursor(c, "default");
}
static void pointerLeave(void*, wl_pointer*, uint32_t, wl_surface*) {}
static void pointerMotion(void* data, wl_pointer*, uint32_t,
                          wl_fixed_t x, wl_fixed_t y) {
    Client* c = (Client*)data;
    if (!g_app) return;
    double mx = wl_fixed_to_double(x), my = wl_fixed_to_double(y);
    g_app->mouseX = mx; g_app->mouseY = my;
    if (g_app->seeking) {
        double f = std::clamp((mx - g_app->seekBarX) / std::max(1.0, g_app->seekBarW), 0.0, 1.0);
        int64_t dur = g_app->player.duration();
        if (dur > 0) g_app->player.seekTo((int64_t)(f * dur));
    } else if (g_app->volDrag) {
        double f = std::clamp((mx - g_app->volBarX) / std::max(1.0, g_app->volBarW), 0.0, 1.0);
        g_app->volume = (int)lround(f * 100);
        g_app->player.setVolume(g_app->volume);
    }
    hoverCursor(c);
    c->dirty = true;
}
static void pointerButton(void* data, wl_pointer*, uint32_t serial, uint32_t, uint32_t button,
                          uint32_t state) {
    Client* c = (Client*)data;
    c->lastSerial = serial;
    if (!g_app) return;
    bool pressed = state == WL_POINTER_BUTTON_STATE_PRESSED;
    if (button == 0x110 /* BTN_LEFT */) {
        if (pressed) {
            g_app->handleClick(g_app->mouseX, g_app->mouseY);
            hoverCursor(c);
        } else {
            g_app->seeking = false;
            g_app->volDrag = false;
        }
        c->dirty = true;
    }
}
static void pointerAxis(void* data, wl_pointer*, uint32_t, uint32_t axis, wl_fixed_t value) {
    Client* c = (Client*)data;
    if (!g_app || axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    g_app->scrollAcc += wl_fixed_to_double(value);
    bool zoom = c->ctrlDown();
    while (g_app->scrollAcc > 10) { zoom ? g_app->zoomBy(-1) : g_app->moveSel(+1); g_app->scrollAcc -= 10; }
    while (g_app->scrollAcc < -10) { zoom ? g_app->zoomBy(+1) : g_app->moveSel(-1); g_app->scrollAcc += 10; }
    c->dirty = true;
}
static void pointerFrame(void*, wl_pointer*) {}
static void pointerAxisSource(void*, wl_pointer*, uint32_t) {}
static void pointerAxisStop(void*, wl_pointer*, uint32_t, uint32_t) {}
static void pointerAxisDiscrete(void* data, wl_pointer*, uint32_t axis, int32_t discrete) {
    Client* c = (Client*)data;
    if (!g_app || axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    if (c->ctrlDown()) { if (discrete != 0) g_app->zoomBy(discrete < 0 ? +1 : -1); }
    else g_app->moveSel(discrete);
    c->dirty = true;
}
static void pointerAxisValue120(void* data, wl_pointer*, uint32_t axis, int32_t value120) {
    Client* c = (Client*)data;
    if (!g_app || axis != WL_POINTER_AXIS_VERTICAL_SCROLL || value120 == 0) return;
    if (c->ctrlDown()) g_app->zoomBy(value120 < 0 ? +1 : -1);
    else g_app->moveSel(value120 / 120);
    c->dirty = true;
}
static void pointerAxisRelDir(void*, wl_pointer*, uint32_t, uint32_t) {}
static void pointerWarp(void* data, wl_pointer*, wl_fixed_t x, wl_fixed_t y) {
    Client* c = (Client*)data;
    if (g_app) { g_app->mouseX = wl_fixed_to_double(x); g_app->mouseY = wl_fixed_to_double(y); }
    c->dirty = true;
}
static const wl_pointer_listener pointerListener = {
    pointerEnter, pointerLeave, pointerMotion, pointerButton, pointerAxis,
    pointerFrame, pointerAxisSource, pointerAxisStop, pointerAxisDiscrete,
    pointerAxisValue120, pointerAxisRelDir, pointerWarp,
};

static void keyboardKeymap(void* data, wl_keyboard*, uint32_t format, int32_t fd, uint32_t size) {
    Client* c = (Client*)data;
    if (c->xkbState) { xkb_state_unref(c->xkbState); c->xkbState = nullptr; }
    if (c->xkbKeymap) { xkb_keymap_unref(c->xkbKeymap); c->xkbKeymap = nullptr; }
    if (format == XKB_KEYMAP_FORMAT_TEXT_V1 && c->xkbCtx) {
        // The fd offset is not guaranteed rewound by the compositor.
        lseek(fd, 0, SEEK_SET);
        std::string dump;
        dump.resize(size);
        size_t got = 0;
        while (got < size) {
            ssize_t n = read(fd, dump.data() + got, size - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        dump.resize(got);
        c->xkbKeymap = xkb_keymap_new_from_string(c->xkbCtx, dump.c_str(),
                                                  XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (!c->xkbKeymap)  // fall back to the system rules (evdev/us)
            c->xkbKeymap = xkb_keymap_new_from_names(c->xkbCtx, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (c->xkbKeymap) {
            c->xkbState = xkb_state_new(c->xkbKeymap);
            int modIdx = xkb_map_mod_get_index(c->xkbKeymap, XKB_MOD_NAME_CTRL);
            c->ctrlMask = modIdx >= 0 ? (1 << modIdx) : 0;
        }
    }
    close(fd);
}
static void keyboardEnter(void*, wl_keyboard*, uint32_t, wl_surface*, wl_array*) {}
static void keyboardLeave(void*, wl_keyboard*, uint32_t, wl_surface*) {}
static void keyboardKey(void* data, wl_keyboard*, uint32_t serial, uint32_t, uint32_t key,
                        uint32_t state) {
    Client* c = (Client*)data;
    c->lastSerial = serial;
    if (!c->xkbState || !g_app) return;
    uint32_t kc = key + 8;
    xkb_key_direction dir = state == WL_KEYBOARD_KEY_STATE_PRESSED ? XKB_KEY_DOWN : XKB_KEY_UP;
    xkb_state_update_key(c->xkbState, kc, dir);
    if (dir != XKB_KEY_DOWN) return;
    const xkb_keysym_t* syms = nullptr;
    int n = xkb_state_key_get_syms(c->xkbState, kc, &syms);
    if (n <= 0 || !syms) return;
    char utf8[32] = {0};
    int un = xkb_state_key_get_utf8(c->xkbState, kc, utf8, sizeof(utf8) - 1);
    std::string u = un > 0 ? std::string(utf8, (size_t)un) : std::string();
    if (!g_app->handleKey(syms[0], u, c->ctrlDown())) c->running = false;
    c->dirty = true;
}
static void keyboardModifiers(void* data, wl_keyboard*, uint32_t, uint32_t dep, uint32_t lat,
                              uint32_t locked, uint32_t group) {
    Client* c = (Client*)data;
    if (c->xkbState) xkb_state_update_mask(c->xkbState, dep, lat, locked, 0, 0, group);
}
static void keyboardRepeatInfo(void*, wl_keyboard*, int32_t, int32_t) {}
static const wl_keyboard_listener keyboardListener = {
    keyboardKeymap, keyboardEnter, keyboardLeave, keyboardKey, keyboardModifiers, keyboardRepeatInfo,
};

static void seatCapabilities(void* data, wl_seat* seat, uint32_t caps) {
    Client* c = (Client*)data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !c->pointer) {
        c->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(c->pointer, &pointerListener, c);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !c->keyboard) {
        c->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(c->keyboard, &keyboardListener, c);
    }
}
static void seatName(void*, wl_seat*, const char*) {}
static const wl_seat_listener seatListener = {seatCapabilities, seatName};

static void outputGeometry(void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t,
                           const char*, const char*, int32_t) {}
static void outputMode(void*, wl_output*, uint32_t, int32_t, int32_t, int32_t) {}
static void outputDone(void*, wl_output*) {}
static void outputScale(void* data, wl_output*, int32_t factor) {
    Client* c = (Client*)data;
    if (factor >= 1 && factor != c->scale) { c->scale = factor; c->dirty = true; }
}
static void outputName(void*, wl_output*, const char*) {}
static void outputDescription(void*, wl_output*, const char*) {}
static const wl_output_listener outputListener = {outputGeometry, outputMode, outputDone, outputScale,
                                                  outputName, outputDescription};

static void wmPing(void*, xdg_wm_base* wm, uint32_t serial) { xdg_wm_base_pong(wm, serial); }
static const xdg_wm_base_listener wmListener = {wmPing};

static void xdgSurfaceConfigure(void* data, xdg_surface* s, uint32_t serial) {
    Client* c = (Client*)data;
    xdg_surface_ack_configure(s, serial);
    c->configured = true;
    c->dirty = true;
}
static const xdg_surface_listener xdgSurfaceListener = {xdgSurfaceConfigure};

static void toplevelConfigure(void* data, xdg_toplevel*, int32_t w, int32_t h, wl_array*) {
    Client* c = (Client*)data;
    if (w > 0) c->pendingW = w;
    if (h > 0) c->pendingH = h;
}
static void toplevelClose(void* data, xdg_toplevel*) {
    ((Client*)data)->running = false;
}
static void toplevelBounds(void*, xdg_toplevel*, int32_t, int32_t) {}
static void toplevelCaps(void*, xdg_toplevel*, wl_array*) {}
static const xdg_toplevel_listener toplevelListener = {
    toplevelConfigure, toplevelClose, toplevelBounds, toplevelCaps,
};

static void shmFormat(void*, wl_shm*, uint32_t) {}
static const wl_shm_listener shmListener = {shmFormat};

static const wl_buffer_listener bufferListener = {bufferRelease};

int runScreenshotTest(Player& player, std::vector<std::string>& files,
                      std::set<std::string>& starred, int& volume, bool& shuffle, int& repeat,
                      bool& showStarredOnly, UiConfig& ui, const char* pngPath) {
    static std::atomic<bool> noQuit{false};
    App app(player, files, starred, volume, shuffle, repeat, showStarredOnly, ui, noQuit);
    app.clampSel();
    app.startMetaScan();
    for (int i = 0; i < 25 && !app.metaAllDone(); i++) usleep(100000);
    if (getenv("MOZART_SHOT_SETTINGS")) app.showSettings = true;
    if (getenv("MOZART_SHOT_HELP")) app.showHelp = true;
    int shotTrack = 0;
    if (const char* st = getenv("MOZART_SHOT_TRACK")) shotTrack = atoi(st);
    if (shotTrack >= 0 && shotTrack < (int)files.size()) app.sel = shotTrack;
    player.setVolume(0);
    if (!files.empty()) {
        player.playIndex(std::clamp(shotTrack, 0, (int)files.size() - 1));
        usleep(500000);
        player.pollAdvance();
        int64_t dur = player.duration();
        if (dur > 0) player.seekTo(dur * 35 / 100);
        usleep(50000);
        player.pollAdvance();
    }
    cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 960, 620);
    cairo_t* cr = cairo_create(surf);
    app.draw(cr, 960, 620);
    cairo_surface_flush(surf);
    cairo_status_t st = cairo_surface_write_to_png(surf, pngPath);
    app.stopMetaScan();
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    return st == CAIRO_STATUS_SUCCESS ? 0 : -1;
}

int runWaylandUI(Player& player, std::vector<std::string>& files,
                 std::set<std::string>& starred, int& volume, bool& shuffle, int& repeat,
                 bool& showStarredOnly, int sel, UiConfig& ui,
                 const std::atomic<bool>& quitSignal,
                 const std::function<void()>& onTick) {
    Client client;
    App app(player, files, starred, volume, shuffle, repeat, showStarredOnly, ui, quitSignal);
    app.sel = sel;
    g_app = &app;
    g_client = &client;

    client.disp = wl_display_connect(nullptr);
    if (!client.disp) return -1;
    wl_registry* reg = wl_display_get_registry(client.disp);
    wl_registry_add_listener(reg, &registryListener, &client);
    client.xkbCtx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);

    wl_display_roundtrip(client.disp);
    if (!client.comp || !client.shm || !client.wm) {
        wl_registry_destroy(reg);
        wl_display_disconnect(client.disp);
        return -1;
    }
    if (client.seat) wl_seat_add_listener(client.seat, &seatListener, &client);
    if (client.output) wl_output_add_listener(client.output, &outputListener, &client);
    if (client.shm) wl_shm_add_listener(client.shm, &shmListener, &client);
    wl_display_roundtrip(client.disp);

    client.cursorTheme = wl_cursor_theme_load(nullptr, 32, client.shm);

    client.surface = wl_compositor_create_surface(client.comp);
    client.xdgSurface = xdg_wm_base_get_xdg_surface(client.wm, client.surface);
    xdg_surface_add_listener(client.xdgSurface, &xdgSurfaceListener, &client);
    client.toplevel = xdg_surface_get_toplevel(client.xdgSurface);
    xdg_toplevel_add_listener(client.toplevel, &toplevelListener, &client);
    xdg_toplevel_set_app_id(client.toplevel, "mozart");
    xdg_toplevel_set_title(client.toplevel, "Mozart");
    wl_surface_commit(client.surface);

    auto ensureBuffers = [&]() -> bool {
        int pw = client.width * client.scale, ph = client.height * client.scale;
        if (pw <= 0 || ph <= 0) return false;
        if (client.pool.pool && (client.pool.pw != pw || client.pool.ph != ph || client.pool.stride != pw * 4))
            client.destroyPool();
        if (!client.pool.pool && !client.createPool()) return false;
        size_t bufSize = (size_t)client.pool.stride * client.pool.ph;
        for (int i = 0; i < 2; i++) {
            auto& b = client.pool.bufs[i];
            if (!b.buf) {
                b.buf = wl_shm_pool_create_buffer(client.pool.pool, (off_t)(i * bufSize),
                                                  client.pool.pw, client.pool.ph,
                                                  client.pool.stride, WL_SHM_FORMAT_ARGB8888);
                wl_buffer_add_listener(b.buf, &bufferListener, &b.busy);
            }
        }
        return true;
    };

    auto firstCommitAt = std::chrono::steady_clock::now();
    auto commitFrame = [&]() -> bool {
        // Standard compositors send xdg_surface.configure promptly after
        // the first commit. Some (incl. umbriel) never do until a buffer
        // is attached, so after a grace period draw the initial frame at
        // the default size anyway; a later configure resizes us.
        if (!client.configured &&
            std::chrono::steady_clock::now() - firstCommitAt <
                std::chrono::milliseconds(500))
            return false;
        if (client.pendingW > 0 && client.pendingH > 0 &&
            (client.pendingW != client.width || client.pendingH != client.height)) {
            client.width = client.pendingW;
            client.height = client.pendingH;
            client.pendingW = client.pendingH = 0;
        }
        if (!ensureBuffers()) return false;
        int idx = -1;
        for (int i = 0; i < 2; i++)
            if (!client.pool.bufs[i].busy) { idx = i; break; }
        if (idx < 0) return false;
        auto& b = client.pool.bufs[idx];
        size_t bufSize = (size_t)client.pool.stride * client.pool.ph;
        uint8_t* ptr = client.pool.data + idx * bufSize;
        cairo_surface_t* surf = cairo_image_surface_create_for_data(
            ptr, CAIRO_FORMAT_ARGB32, client.pool.pw, client.pool.ph, client.pool.stride);
        cairo_t* cr = cairo_create(surf);
        cairo_scale(cr, client.scale, client.scale);
        app.draw(cr, client.width, client.height);
        cairo_surface_flush(surf);
        cairo_destroy(cr);
        cairo_surface_destroy(surf);

        b.busy = 1;
        wl_surface_attach(client.surface, b.buf, 0, 0);
        wl_surface_set_buffer_scale(client.surface, client.scale);
        wl_surface_damage_buffer(client.surface, 0, 0, client.pool.pw, client.pool.ph);
        wl_surface_commit(client.surface);
        return true;
    };

    app.startMetaScan();
    std::string lastTitleKey;
    int tick = 0;
    while (client.running && !quitSignal.load()) {
        player.pollAdvance();
        if (onTick) onTick();

        int cur = player.currentIndex();
        std::string titleKey = std::to_string(cur) + "|" + player.currentTitle() +
                               "|" + player.currentArtist() + "|" +
                               (player.isPlaying() ? "1" : "0");
        if (titleKey != lastTitleKey) {
            lastTitleKey = titleKey;
            std::string t = "Mozart";
            if (cur >= 0 && !player.currentTitle().empty()) {
                t += " — ";
                if (!player.currentArtist().empty()) t += player.currentArtist() + " – ";
                t += player.currentTitle();
            }
            xdg_toplevel_set_title(client.toplevel, t.c_str());
            client.dirty = true;
        }

        if (client.dirty || player.isPlaying()) {
            if (commitFrame()) client.dirty = false;
        }

        int timeout = (player.isPlaying() || app.seeking || app.volDrag ||
                       app.showSettings || app.showHelp) ? 33 : 250;
        // Flush queued requests (initial commit, attaches, titles):
        // wl_display_prepare_read does not guarantee this, and an
        // unflushed first commit means the compositor never sends
        // the initial configure.
        wl_display_flush(client.disp);
        while (wl_display_prepare_read(client.disp) != 0)
            wl_display_dispatch_pending(client.disp);
        struct pollfd pfd { wl_display_get_fd(client.disp), POLLIN, 0 };
        int pret = poll(&pfd, 1, timeout);
        if (pret > 0 && (pfd.revents & POLLIN)) wl_display_read_events(client.disp);
        else wl_display_cancel_read(client.disp);
        wl_display_dispatch_pending(client.disp);

        if (++tick % 300 == 0 && (player.isPlaying() || player.isPaused())) app.saveAll();
    }

    app.stopMetaScan();
    app.saveAll();
    if (app.art) g_object_unref(app.art);
    for (auto& kv : app.thumbs) if (kv.second) g_object_unref(kv.second);

    client.destroyPool();
    if (client.toplevel) xdg_toplevel_destroy(client.toplevel);
    if (client.xdgSurface) xdg_surface_destroy(client.xdgSurface);
    if (client.cursorSurface) wl_surface_destroy(client.cursorSurface);
    if (client.surface) wl_surface_destroy(client.surface);
    if (client.pointer) wl_pointer_release(client.pointer);
    if (client.keyboard) wl_keyboard_release(client.keyboard);
    if (client.seat) wl_seat_release(client.seat);
    if (client.output) wl_output_release(client.output);
    if (client.wm) xdg_wm_base_destroy(client.wm);
    if (client.comp) wl_compositor_destroy(client.comp);
    if (client.shm) wl_shm_destroy(client.shm);
    if (client.cursorTheme) wl_cursor_theme_destroy(client.cursorTheme);
    if (client.xkbState) xkb_state_unref(client.xkbState);
    if (client.xkbKeymap) xkb_keymap_unref(client.xkbKeymap);
    if (client.xkbCtx) xkb_context_unref(client.xkbCtx);
    wl_registry_destroy(reg);
    wl_display_disconnect(client.disp);
    g_app = nullptr;
    g_client = nullptr;
    return 0;
}






