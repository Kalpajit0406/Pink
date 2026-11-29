// Scripted input (cluster E, round 3): reproducible menu/world drives.
//
// Fork evidence: crates/victory-hle/src/modules/gameinput.rs:2845-2920.
//   VICTORY_KEYS=<seconds>:<key>,... or VICTORY_KEYS_FILE=<file> — a text file
//   an external driver appends lines to while the title runs
//   (`<key> [<hold s> [<after s>]]`, polled every 50 ms,
//   VICTORY_KEYS_FROM=world anchors the timeline to the world's first frame).
//
// Pink equivalent: LEONIDA_KEYS / LEONIDA_KEYS_FILE / LEONIDA_KEYS_FROM,
// same file format, same 50 ms poll, same world-first-frame anchor.
//
// This header is the parser + the held-keys state. It does NOT inject keys
// itself: the GameInput shim (runtime/shims/gameinput_script.h, which owns
// the pad-button script LEONIDA_INPUT_SCRIPT) calls keys_down() each poll
// and merges the returned virtual-key codes with the live keys, exactly as
// the fork's scripted() merges with live(). Key injection stays in the one
// place that already owns input; this file only decides WHICH keys are down
// and WHEN.
//
// Pure parsing is portable and unit-tested in runtime/test/scripted_input_test.cpp.
// The file-watcher thread is Windows-only (_WIN32); on other platforms the
// file form is parsed but never polled.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fstream>
#endif

namespace leonida::scripted_input {

// One held key: virtual-key code held over [from, to) on the script clock.
struct KeyHold {
    std::chrono::duration<double> from;
    std::chrono::duration<double> to;
    std::uint8_t vk = 0;
};

// Virtual-key codes for the names the file/spec format uses. Single letters
// and digits map to themselves; the named keys are the Win32 VK_* values.
// Unknown names return 0 (the entry is dropped, never guessed).
inline std::uint8_t key_code(const std::string& name) {
    if (name.size() == 1) {
        const char c = name[0];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
            return static_cast<std::uint8_t>(c >= 'a' ? c - 'a' + 'A' : c);
        }
        if (c >= '0' && c <= '9') return static_cast<std::uint8_t>(c);
    }
    static const struct {
        const char* name;
        std::uint8_t vk;
    } kNamed[] = {
        {"Enter", 0x0D}, {"Escape", 0x1B}, {"Esc", 0x1B}, {"Space", 0x20}, {"Tab", 0x09},
        {"Backspace", 0x08}, {"Up", 0x26}, {"Down", 0x28}, {"Left", 0x25}, {"Right", 0x27},
        {"Shift", 0x10}, {"Ctrl", 0x11}, {"Control", 0x11}, {"Alt", 0x12},
        {"F1", 0x70}, {"F2", 0x71}, {"F3", 0x72}, {"F4", 0x73}, {"F5", 0x74}, {"F6", 0x75},
        {"F7", 0x76}, {"F8", 0x77}, {"F9", 0x78}, {"F10", 0x79}, {"F11", 0x7A}, {"F12", 0x7B},
    };
    for (const auto& entry : kNamed) {
        if (name == entry.name) return entry.vk;
    }
    return 0;
}

inline bool parse_seconds(const std::string& text, double& out) {
    if (text.empty()) return false;
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || *end != '\0' || !(value >= 0.0)) return false;
    out = value;
    return true;
}

// LEONIDA_KEYS entry: "<seconds>:<key>" (held 200 ms) or
// "<from>-<to>:<key>". Returns false for a malformed entry.
inline bool parse_keys_entry(const std::string& entry, KeyHold& out) {
    const std::size_t colon = entry.find(':');
    if (colon == std::string::npos) return false;
    const std::string at = entry.substr(0, colon);
    const std::string key = entry.substr(colon + 1);
    const std::uint8_t vk = key_code(key);
    if (vk == 0) return false;
    const std::size_t dash = at.find('-');
    double from = 0.0, to = 0.0;
    if (dash == std::string::npos) {
        if (!parse_seconds(at, from)) return false;
        to = from + 0.2;
    } else {
        if (!parse_seconds(at.substr(0, dash), from)) return false;
        if (!parse_seconds(at.substr(dash + 1), to)) return false;
        if (to < from) return false;
    }
    out = KeyHold{std::chrono::duration<double>(from), std::chrono::duration<double>(to), vk};
    return true;
}

inline std::vector<KeyHold> parse_keys_spec(const char* text) {
    std::vector<KeyHold> holds;
    if (text == nullptr) return holds;
    std::string rest(text);
    std::size_t pos = 0;
    while (pos <= rest.size()) {
        const std::size_t comma = rest.find(',', pos);
        const std::string entry =
            rest.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        KeyHold hold;
        if (parse_keys_entry(entry, hold)) holds.push_back(hold);
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return holds;
}

// One LEONIDA_KEYS_FILE line: "<key> [<hold s> [<after s>]]", held 0.2 s by
// default, starting `after` seconds after the line is read (0 by default).
// Hold is capped at 60 s, after at 600 s (fork's caps). `read` is the time
// the line was read. Returns false for a blank/unknown line.
inline bool parse_keys_file_line(const std::string& line,
                                 std::chrono::steady_clock::time_point read, KeyHold& out) {
    std::string key;
    double hold = 0.2, after = 0.0;
    int scanned = 0;
    char key_buf[64] = {};
    // sscanf-style split without pulling in <sstream> on the hot path.
    const char* p = line.c_str();
    while (*p == ' ' || *p == '\t') ++p;
    std::size_t k = 0;
    while (*p != '\0' && *p != ' ' && *p != '\t' && k + 1 < sizeof(key_buf)) key_buf[k++] = *p++;
    key_buf[k] = '\0';
    key = key_buf;
    if (key.empty()) return false;
    const std::uint8_t vk = key_code(key);
    if (vk == 0) return false;
    char* end = nullptr;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p != '\0') {
        const double h = std::strtod(p, &end);
        if (end != p && h >= 0.0) {
            hold = std::min(h, 60.0);
            p = end;
            ++scanned;
        }
        while (*p == ' ' || *p == '\t') ++p;
        if (*p != '\0') {
            const double a = std::strtod(p, &end);
            if (end != p && a >= 0.0) {
                after = std::min(a, 600.0);
                ++scanned;
            }
        }
    }
    (void)scanned;
    const auto from = read + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                std::chrono::duration<double>(after));
    const auto to = from + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                               std::chrono::duration<double>(hold));
    // Store as durations from `read` so the caller can compare on one clock.
    out = KeyHold{std::chrono::duration<double>(after), std::chrono::duration<double>(after + hold),
                  vk};
    (void)from;
    (void)to;
    return true;
}

// Whether the script clock is anchored to the world's first frame
// (LEONIDA_KEYS_FROM=world). Without the anchor the clock starts at process
// start; with it, scripted keys stay silent until note_world_first_frame().
inline bool keys_from_world() {
    const char* value = std::getenv("LEONIDA_KEYS_FROM");
    return value != nullptr && std::strcmp(value, "world") == 0;
}

class ScriptedKeys {
  public:
    ScriptedKeys()
        : start_(std::chrono::steady_clock::now()),
          spec_(parse_keys_spec(std::getenv("LEONIDA_KEYS"))),
          from_world_(keys_from_world()) {
        // LEONIDA_KEYS_FROM=world is recognised but unwired (review fix F8):
        // note_world_first_frame() has no caller yet, so scripted keys would
        // stay silent forever with no signal. Say so loudly, once, instead of
        // letting the silence look like a working harness.
        if (from_world_) {
            std::fprintf(stderr,
                         "[rt] scripted-input: LEONIDA_KEYS_FROM=world is set, but no "
                         "world-first-frame signal exists in this build yet — scripted "
                         "keys will stay silent. Unset it (the clock starts at process "
                         "start) until the anchor lands.\n");
        }
#ifdef _WIN32
        // LEONIDA_KEYS_FILE: a text file an external driver appends lines to
        // while the title runs. A watcher thread reads what was appended
        // every 50 ms; lines already in the file before the run are skipped.
        // Not held back by LEONIDA_KEYS_FROM (a driver passes the menus
        // this way), matching the fork.
        const char* path = std::getenv("LEONIDA_KEYS_FILE");
        if (path != nullptr && *path != '\0') {
            file_path_ = path;
            watcher_ = std::thread([this] { watch_file(); });
        }
#endif
    }

    ~ScriptedKeys() {
#ifdef _WIN32
        stop_watcher_ = true;
        if (watcher_.joinable()) watcher_.join();
#endif
    }

    // The world's first frame arrived: start the script clock now (only
    // when LEONIDA_KEYS_FROM=world; otherwise a no-op).
    void note_world_first_frame() {
        std::lock_guard<std::mutex> guard(mutex_);
        if (from_world_ && !world_seen_) {
            world_seen_ = true;
            start_ = std::chrono::steady_clock::now();
        }
    }

    // Virtual-key codes held right now, on the script clock. Empty until
    // the world anchor fires when LEONIDA_KEYS_FROM=world.
    std::vector<std::uint8_t> keys_down() {
        std::lock_guard<std::mutex> guard(mutex_);
        if (from_world_ && !world_seen_) return {};
        const auto now = std::chrono::steady_clock::now() - start_;
        std::vector<std::uint8_t> down;
        for (const KeyHold& hold : spec_) {
            if (hold.from <= now && now < hold.to) down.push_back(hold.vk);
        }
        for (const KeyHold& hold : live_) {
            if (hold.from <= now && now < hold.to) down.push_back(hold.vk);
        }
        return down;
    }

    // Test seam: inject a file line as if the watcher thread just read it.
    void inject_file_line(const std::string& line) {
        KeyHold hold;
        if (!parse_keys_file_line(line, std::chrono::steady_clock::now(), hold)) return;
        std::lock_guard<std::mutex> guard(mutex_);
        const auto now = std::chrono::steady_clock::now() - start_;
        // Convert the line's relative offsets onto the script clock.
        live_.push_back(KeyHold{now + hold.from, now + hold.to, hold.vk});
    }

    std::size_t spec_count() const { return spec_.size(); }

  private:
#ifdef _WIN32
    void watch_file() {
        std::ifstream file(file_path_, std::ios::binary | std::ios::ate);
        if (!file) return;
        std::streampos at = file.tellg();
        std::string rest;
        while (!stop_watcher_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            std::ifstream in(file_path_, std::ios::binary);
            if (!in) continue;
            in.seekg(at);
            std::string chunk((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (chunk.empty()) continue;
            at = in.tellg();
            rest += chunk;
            std::size_t nl = 0;
            while ((nl = rest.find('\n')) != std::string::npos) {
                std::string line = rest.substr(0, nl);
                rest.erase(0, nl + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                inject_file_line(line);
            }
        }
    }
#endif

    std::mutex mutex_;
    std::chrono::steady_clock::time_point start_;
    std::vector<KeyHold> spec_;
    std::vector<KeyHold> live_;
    bool from_world_ = false;
    bool world_seen_ = false;
#ifdef _WIN32
    std::string file_path_;
    std::thread watcher_;
    std::atomic<bool> stop_watcher_{false};
#endif
};

}  // namespace leonida::scripted_input
