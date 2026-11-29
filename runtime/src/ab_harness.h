// A/B harness (cluster E, round 3): one run measures both sides in the same scene.
//
// Fork evidence: crates/victory-gpu/src/ab.rs (132 lines).
//   VICTORY_AB=<seconds>,<switch>[,...] — every N seconds, at a present, the
//   next phase begins; switch n is on in phases whose number has bit n, so all
//   combinations cycle repeatedly; each phase's frame times are logged at its
//   end (first second excluded).
//
// Pink equivalent: LEONIDA_AB=<seconds>,<switch>[,...] with the same rules.
// Switches named here stop going by their own LEONIDA_* variable: every call
// to leonida_env_toggled()/leonida_env_asked_for() for a named switch returns
// the current phase bit instead (registered through env_switch.h's A/B
// lookup slot when install() runs). That is the only live-flip path in the
// tree — see env_switch.h.
//
// Wiring: call leonida::ab::install() once at startup; call
// leonida::ab::note_presented(draws) from the present path (xbox_present /
// WindowPresenter submit path). The returned string, when non-empty, is one
// log line for the phase that just ended. Pure logic (parse, phase math,
// summary) is portable and unit-tested in runtime/test/ab_harness_test.cpp;
// only install() touches the process environment.
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "env_switch.h"

namespace leonida::ab {

// Parsed LEONIDA_AB value. seconds must be > 1.0; 1..8 switches.
struct Config {
    double seconds = 0.0;
    std::vector<std::string> switches;
};

inline bool parse_config(const char* text, Config& out) {
    if (text == nullptr || *text == '\0') return false;
    std::vector<std::string> parts;
    const char* p = text;
    while (true) {
        const char* comma = std::strchr(p, ',');
        std::string part(p, comma == nullptr ? std::strlen(p) : static_cast<std::size_t>(comma - p));
        // Trim spaces.
        const std::size_t first = part.find_first_not_of(" \t");
        const std::size_t last = part.find_last_not_of(" \t");
        parts.push_back(first == std::string::npos ? std::string()
                                                   : part.substr(first, last - first + 1));
        if (comma == nullptr) break;
        p = comma + 1;
    }
    if (parts.empty()) return false;
    char* end = nullptr;
    const double seconds = std::strtod(parts[0].c_str(), &end);
    if (end == parts[0].c_str() || *end != '\0' || !(seconds > 1.0)) return false;
    std::vector<std::string> switches;
    for (std::size_t i = 1; i < parts.size(); ++i) {
        if (!parts[i].empty()) switches.push_back(parts[i]);
    }
    if (switches.empty() || switches.size() > 8) return false;
    out.seconds = seconds;
    out.switches = std::move(switches);
    return true;
}

// Phase bits for a phase number: phase % (1 << switch_count).
inline std::uint32_t phase_bits(std::uint64_t phase, std::size_t switch_count) {
    if (switch_count == 0) return 0;
    return static_cast<std::uint32_t>(phase % (std::uint64_t{1} << switch_count));
}

inline bool bit_on(std::uint32_t bits, std::size_t n) { return (bits >> n & 1u) != 0; }

// Mean / median / p90 of frame times in ms. Mirrors the fork's summary().
inline void summarize_frames(std::vector<float>& frames, float& mean, float& median, float& p90) {
    if (frames.empty()) {
        mean = median = p90 = 0.0f;
        return;
    }
    double sum = 0.0;
    for (float f : frames) sum += f;
    mean = static_cast<float>(sum / static_cast<double>(frames.size()));
    std::sort(frames.begin(), frames.end());
    median = frames[frames.size() / 2];
    p90 = frames[frames.size() * 9 / 10];
}

class Harness {
  public:
    explicit Harness(Config config)
        : config_(std::move(config)), started_(std::chrono::steady_clock::now()) {}

    const Config& config() const { return config_; }

    // Bit index of a switch name, or -1 when the harness does not own it.
    int bit_for(const char* name) const {
        if (name == nullptr) return -1;
        for (std::size_t i = 0; i < config_.switches.size(); ++i) {
            if (config_.switches[i] == name) return static_cast<int>(i);
        }
        return -1;
    }

    bool switch_on_now(const char* name) const {
        const int bit = bit_for(name);
        if (bit < 0) return false;
        return bit_on(current_bits(), static_cast<std::size_t>(bit));
    }

    std::uint32_t current_bits() const {
        std::lock_guard<std::mutex> guard(mutex_);
        return phase_bits(phase_number_locked(), config_.switches.size());
    }

    // Called at each present. `draws` is the cumulative drawn count (as the
    // fork's draw::drawn()). Returns the phase-end log line when a phase just
    // ended, else an empty string. Frame times from a phase's first second
    // are excluded (warm-up after the switch flip).
    std::string note_presented(std::uint64_t draws) {
        std::lock_guard<std::mutex> guard(mutex_);
        const auto now = std::chrono::steady_clock::now();
        if (!phase_.started) {
            phase_.started = true;
            phase_.began = now;
            phase_.last = now;
            phase_.drawn = draws;
            phase_.number = 0;
            return std::string();
        }
        const double since_began = std::chrono::duration<double>(now - phase_.began).count();
        if (since_began > 1.0) {
            const float ms =
                static_cast<float>(std::chrono::duration<double>(now - phase_.last).count() * 1000.0);
            if (std::isfinite(ms) && ms >= 0.0f) phase_.frames.push_back(ms);
            phase_.draws += draws - phase_.drawn;
        }
        phase_.last = now;
        phase_.drawn = draws;
        const std::uint64_t number = static_cast<std::uint64_t>(
            std::chrono::duration<double>(now - started_).count() / config_.seconds);
        if (number == phase_.number) return std::string();
        const std::uint32_t was = phase_bits(phase_.number, config_.switches.size());
        const std::uint32_t will = phase_bits(number, config_.switches.size());
        float mean = 0.0f, median = 0.0f, p90 = 0.0f;
        summarize_frames(phase_.frames, mean, median, p90);
        const double draws_per_frame =
            phase_.frames.empty() ? 0.0
                                  : static_cast<double>(phase_.draws) /
                                        static_cast<double>(phase_.frames.size());
        std::string on_list;
        for (std::size_t i = 0; i < config_.switches.size(); ++i) {
            if (bit_on(was, i)) {
                if (!on_list.empty()) on_list += ' ';
                on_list += config_.switches[i];
            }
        }
        char line[1024];
        std::snprintf(line, sizeof(line),
                      "[rt] ab: phase %llu bits %u on [%s]: %zu frames, mean %.1f ms, "
                      "median %.1f, p90 %.1f, %.0f draws/frame",
                      static_cast<unsigned long long>(phase_.number),
                      static_cast<unsigned>(was), on_list.c_str(), phase_.frames.size(), mean,
                      median, p90, draws_per_frame);
        phase_.number = number;
        phase_.began = now;
        phase_.draws = 0;
        phase_.frames.clear();
        current_bits_ = will;
        return std::string(line);
    }

  private:
    std::uint64_t phase_number_locked() const {
        return static_cast<std::uint64_t>(std::chrono::duration<double>(
                                              std::chrono::steady_clock::now() - started_)
                                              .count() /
                                          config_.seconds);
    }

    Config config_;
    std::chrono::steady_clock::time_point started_;
    mutable std::mutex mutex_;
    struct Phase {
        bool started = false;
        std::chrono::steady_clock::time_point began{};
        std::chrono::steady_clock::time_point last{};
        std::uint64_t number = 0;
        std::uint64_t drawn = 0;
        std::uint64_t draws = 0;
        std::vector<float> frames;
    };
    Phase phase_;
    std::uint32_t current_bits_ = 0;
};

inline Harness*& harness_slot() {
    static Harness* harness = nullptr;
    return harness;
}

// A/B lookup for env_switch.h: a named switch is decided by the harness.
inline bool ab_lookup(const char* name, bool* out) {
    Harness* harness = harness_slot();
    if (harness == nullptr || out == nullptr) return false;
    if (harness->bit_for(name) < 0) return false;
    *out = harness->switch_on_now(name);
    return true;
}

// Reads LEONIDA_AB once. Returns false (no harness) when unset or malformed.
inline bool install() {
    const char* text = std::getenv("LEONIDA_AB");
    Config config;
    if (!parse_config(text, config)) return false;
    static Harness harness{config};
    harness_slot() = &harness;
    leonida::leonida_env_set_ab_lookup(&ab_lookup);
    std::fprintf(stderr,
                 "[rt] ab: LEONIDA_AB=%.1fs, switches:", config.seconds);
    for (const auto& s : config.switches) std::fprintf(stderr, " %s", s.c_str());
    std::fprintf(stderr, "\n");
    return true;
}

inline Harness* harness() { return harness_slot(); }

}  // namespace leonida::ab
