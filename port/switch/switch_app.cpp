#include "app/app.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "android_app.h"
#include "core/log.h"
#include "settings_default.h"
#include "switch_platform.h"

namespace app {

namespace {
std::filesystem::path g_exe_dir = "sdmc:/switch/rekanged";
float g_render_scale = 1.0f;
bool g_rumble = true;
std::atomic<bool> g_quit{false};

std::string Trim(std::string text) {
    const auto not_space = [](unsigned char c) { return !std::isspace(c); };
    text.erase(text.begin(), std::find_if(text.begin(), text.end(), not_space));
    text.erase(std::find_if(text.rbegin(), text.rend(), not_space).base(), text.end());
    return text;
}

std::string StripComment(std::string line) {
    bool single = false, double_quote = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '\'' && !double_quote) single = !single;
        else if (c == '"' && !single) double_quote = !double_quote;
        else if (c == '#' && !single && !double_quote) {
            line.resize(i);
            break;
        }
    }
    return line;
}

std::string StripQuotes(std::string value) {
    if (value.size() >= 2) {
        const char first = value.front(), last = value.back();
        if ((first == '"' && last == '"') || (first == '\'' && last == '\'')) return value.substr(1, value.size() - 2);
    }
    return value;
}

bool ParseBool(const std::string& value, bool& out) {
    std::string lower;
    lower.reserve(value.size());
    for (char c : value) lower.push_back(char(std::tolower(static_cast<unsigned char>(c))));
    if (lower == "true" || lower == "1" || lower == "yes" || lower == "on") {
        out = true;
        return true;
    }
    if (lower == "false" || lower == "0" || lower == "no" || lower == "off") {
        out = false;
        return true;
    }
    return false;
}

bool ParseU32(const std::string& value, uint32_t& out) {
    if (value.empty() || value.front() == '-') return false;
    char* end = nullptr;
    errno = 0;
    const unsigned long parsed = std::strtoul(value.c_str(), &end, 10);
    if (errno || !end || *end || parsed > 0xFFFFFFFFul) return false;
    out = uint32_t(parsed);
    return true;
}

bool ParseFloat(const std::string& value, float& out) {
    if (value.empty()) return false;
    char* end = nullptr;
    errno = 0;
    const double parsed = std::strtod(value.c_str(), &end);
    if (errno || !end || *end || !std::isfinite(parsed)) return false;
    out = float(parsed);
    return true;
}

// One flat TOML key per line. Sections are ignored so a copied PC settings file still loads.
bool Apply(Settings& s, const std::string& key, const std::string& raw, int line) {
    const std::string value = StripQuotes(raw);
    bool ok = false;
    if (key == "output_width" || key == "width") {
        uint32_t v = 0;
        ok = ParseU32(value, v) && v >= 320 && v <= 1920 && (v % 2) == 0;
        if (ok) s.width = v;
    } else if (key == "output_height" || key == "height") {
        uint32_t v = 0;
        ok = ParseU32(value, v) && v >= 240 && v <= 1080 && (v % 2) == 0;
        if (ok) s.height = v;
    } else if (key == "render_scale") {
        float v = 0.0f;
        ok = ParseFloat(value, v) && v >= 0.5f && v <= 2.0f;
        if (ok) g_render_scale = v;
    } else if (key == "aniso" || key == "anisotropic_filtering") {
        uint32_t v = 0;
        ok = ParseU32(value, v) && v <= 16;
        if (ok) s.aniso = v;
    } else if (key == "wide_screen") {
        ok = ParseBool(value, s.wide_screen);
    } else if (key == "rumble") {
        ok = ParseBool(value, g_rumble);
    } else if (key == "async_shaders") {
        ok = ParseBool(value, AndroidSettings().async_shaders);
    } else if (key == "feedback_copies") {
        ok = ParseBool(value, AndroidSettings().feedback_copies);
    } else if (key == "gpu_sync") {
        ok = ParseBool(value, AndroidSettings().gpu_sync);
    } else if (key == "fps_cap") {
        uint32_t v = 0;
        ok = ParseU32(value, v) && (v == 0 || (v >= 20 && v <= 60));
        if (ok) s.fps_cap = v;
    } else if (key == "skid_volume") {
        uint32_t v = 0;
        ok = ParseU32(value, v) && v <= 100;
        if (ok) s.skid_volume = v;
    } else if (key == "boss_triad_thug") {
        ok = ParseU32(value, s.boss_triad_thug);
    } else if (key == "boss_cary") {
        ok = ParseU32(value, s.boss_cary);
    } else if (key == "boss_feng") {
        ok = ParseU32(value, s.boss_feng);
    } else if (key == "boss_sniper") {
        ok = ParseU32(value, s.boss_sniper);
    } else {
        LOGW("settings: line %d: unknown key '%s'", line, key.c_str());
        return true;
    }
    if (!ok) LOGW("settings: line %d: invalid value for %s: %s", line, key.c_str(), raw.c_str());
    return ok;
}

}  // namespace

void SetExeDir(const std::filesystem::path& dir) { g_exe_dir = dir; }

Settings& Get() {
    static Settings s;
    return s;
}

void Load() {
    Settings& s = Get();
    s.width = 1280;
    s.height = 720;
    s.render_percent = 100;
    s.fps_cap = 30;
    s.wide_screen = true;
    s.skid_volume = 50;
    s.vsync = true;
    s.aniso = 0;
    g_render_scale = 1.0f;
    g_rumble = true;

    // settings.toml lives only in the app/NRO folder (sdmc:/switch/rekanged/). If it does not exist yet,
    // create it from the defaults embedded in the binary.
    const std::filesystem::path path = ExeDir() / "settings.toml";
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (out) {
            out.write(kDefaultSettings, std::string_view(kDefaultSettings).size());
            out.close();
            LOGR("settings: created %s", path.string().c_str());
        } else {
            LOGE("settings: could not create %s; using defaults", path.string().c_str());
        }
    }

    std::ifstream in(path, std::ios::binary);
    if (in) {
        LOGR("settings: using %s", path.string().c_str());
        std::string line;
        int line_no = 0;
        while (std::getline(in, line)) {
            ++line_no;
            if (line_no == 1 && line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF) {
                line.erase(0, 3);
            }
            line = Trim(StripComment(line));
            if (line.empty() || line.front() == '[') continue;
            const size_t equals = line.find('=');
            if (equals == std::string::npos) {
                LOGW("settings: line %d: expected key = value", line_no);
                continue;
            }
            const std::string key = Trim(line.substr(0, equals));
            const std::string value = Trim(line.substr(equals + 1));
            if (key.empty()) {
                LOGW("settings: line %d: empty key", line_no);
                continue;
            }
            Apply(s, key, value, line_no);
        }
    } else {
        LOGE("settings: could not open %s; using defaults", path.string().c_str());
    }

    AndroidSettings().render_scale = g_render_scale;
    LogSettings();
}

// What the game's own menus change (SCREEN, FPS, BOSS TRACK) goes back into settings.toml: each value in its line, the
// comments and everything else as they are, a key the file does not have added at its end.
void Save() {
    const Settings& s = Get();
    const std::pair<const char*, std::string> values[] = {
        {"wide_screen", s.wide_screen ? "true" : "false"},
        {"fps_cap", std::to_string(s.fps_cap)},
        {"boss_triad_thug", std::to_string(s.boss_triad_thug)},
        {"boss_cary", std::to_string(s.boss_cary)},
        {"boss_feng", std::to_string(s.boss_feng)},
        {"boss_sniper", std::to_string(s.boss_sniper)},
    };
    const std::filesystem::path path = ExeDir() / "settings.toml";
    std::string text;
    {
        std::ifstream in(path, std::ios::binary);
        if (in) text.assign(std::istreambuf_iterator<char>(in), {});
    }
    const std::string before = text;
    for (const auto& [key, value] : values) {
        bool found = false;
        for (size_t at = 0; at < text.size() && !found;) {
            size_t end = text.find('\n', at);
            if (end == std::string::npos) end = text.size();
            const std::string line = text.substr(at, end - at);
            const size_t equals = line.find('=');
            if (equals != std::string::npos && Trim(line.substr(0, equals)) == key) {
                size_t from = at + equals + 1, to = from;
                while (to < end && text[to] != '#' && text[to] != '\r') to++;
                const bool comment = to < end && text[to] == '#';
                text.replace(from, to - from, " " + value + (comment ? "  " : ""));
                found = true;
            }
            at = end + 1;
        }
        if (!found) {
            if (!text.empty() && text.back() != '\n') text += '\n';
            text += std::string(key) + " = " + value + "\n";
        }
    }
    if (text == before) return;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(text.data(), std::streamsize(text.size()));
    out.close();
    if (!out) LOGE("settings: could not write %s", path.string().c_str());
    else LOGR("settings: saved %s", path.string().c_str());
}

void LogSettings() {
    const Settings& s = Get();
    LOGR("settings: async_shaders=%d feedback_copies=%d gpu_sync=%d", int(AndroidSettings().async_shaders),
         int(AndroidSettings().feedback_copies), int(AndroidSettings().gpu_sync));
    LOGR("settings: output=%ux%u render_scale=%.2f aniso=%u wide_screen=%d fps_cap=%u skid_volume=%u rumble=%d",
         s.width, s.height, AndroidSettings().render_scale, s.aniso, int(s.wide_screen), s.fps_cap, s.skid_volume,
         int(g_rumble));
}

void LogSystem() {
    LOGR("system: Nintendo Switch, output %ux%u, render scale %.2f", Output().width, Output().height,
         AndroidSettings().render_scale);
}

void ApplyDisplay() {}

Mode Output() {
    const Settings& s = Get();
    return {s.width ? s.width : 1280u, s.height ? s.height : 720u};
}

Mode Desktop() { return Output(); }

float RenderScale(uint32_t) { return AndroidSettings().render_scale; }

bool Widescreen() {
    Mode m = Output();
    return m.width * 2 >= m.height * 3;
}

bool RumbleOn() { return g_rumble; }

void RequestQuit() { g_quit = true; }
bool QuitRequested() { return g_quit; }

std::filesystem::path ExeDir() { return g_exe_dir; }

int Instance() { return 0; }

void* Window() { return nullptr; }

bool OpenSplash() { return false; }
void SplashFirstFrame() {}
void CloseSplash() {}
void OpenGameWindow(bool) {}
bool StartHandover() { return false; }
bool HandingOver() { return false; }
void FinishHandover() {}

std::recursive_mutex& UiLock() {
    static std::recursive_mutex m;
    return m;
}

// sleeps out the rest of the frame for fps_cap (the title's Swap, once a frame), then the game's per-frame hook
void Pace() {
    using clock = std::chrono::steady_clock;
    static clock::time_point next = clock::now();
    if (kGame.ui) kGame.ui(0.0);
    const uint32_t cap = Get().fps_cap;
    const auto now = clock::now();
    if (!cap) {
        next = now;
        return;
    }
    const auto period = std::chrono::nanoseconds(1000000000ull / cap);
    next += period;
    if (next < now - period) next = now;
    if (next > now) std::this_thread::sleep_until(next);
}

AndroidExtras& AndroidSettings() {
    // The shared struct carries Android's launcher options; these are the values the Switch front end wants:
    // no touch overlay, plain bilinear present, 16:9. render_scale is replaced by settings.toml in Load().
    static AndroidExtras extras = [] {
        AndroidExtras e;
        e.touch_controls = false;
        e.render_scale = 1.0f;
        e.upscaler = 0;
        e.aspect_mode = 2;
        e.pin_big_cores = false;
        e.hud_mode = 0;
        e.native_aux_rt = false;
        e.half_aux_rt = false;
        e.thermal_drs = false;
        e.low_vram_tex = false;
        e.async_shaders = true;
        e.feedback_copies = false;
        return e;
    }();
    return extras;
}

// The battery temperature only feeds Android's thermal throttling; the Switch path does not use it.
float CachedBatteryTempC() { return 0.0f; }

}  // namespace app

namespace cpu_affinity {
void PinGuestMainThreadFromRuntime() {}
// The frame rate is this thread's time per frame. It keeps core 2, one priority step above the default; the other
// threads may still use that core while it sleeps.
void PinRenderThreadFromRuntime() { port::TakeCore(2); }
void PinBackgroundThreadFromRuntime(const char*) {}
void PollRenderThreadPin() {}
}  // namespace cpu_affinity
