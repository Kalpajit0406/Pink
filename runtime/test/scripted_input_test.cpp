// Unit tests for scripted_input.h pure parsing (cluster E, round 3).
// The file-watcher thread is Windows-only and is not exercised here.
#include <cstdio>
#include <string>
#include <vector>

#include "scripted_input.h"

int main() {
    using namespace leonida::scripted_input;
    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        if (!ok) {
            std::fprintf(stderr, "FAIL: %s\n", what);
            ++failures;
        } else {
            std::printf("PASS: %s\n", what);
        }
    };

    check(key_code("W") == 0x57 && key_code("w") == 0x57, "letter key code");
    check(key_code("Enter") == 0x0D && key_code("Escape") == 0x1B &&
              key_code("Space") == 0x20 && key_code("Up") == 0x26,
          "named key codes");
    check(key_code("Nope") == 0, "unknown key rejected");
    check(key_code("F5") == 0x74, "F-key code");

    KeyHold hold;
    check(parse_keys_entry("5:W", hold) && hold.vk == 0x57 &&
              hold.from.count() == 5.0 && hold.to.count() == 5.2,
          "spec entry defaults to 200 ms hold");
    check(parse_keys_entry("2-4:Enter", hold) && hold.vk == 0x0D &&
              hold.from.count() == 2.0 && hold.to.count() == 4.0,
          "spec entry range form");
    check(!parse_keys_entry("5:Nope", hold), "spec entry rejects unknown key");
    check(!parse_keys_entry("W", hold), "spec entry rejects missing time");
    check(!parse_keys_entry("4-2:W", hold), "spec entry rejects inverted range");

    const auto spec = parse_keys_spec("1:W,3:Enter,9:Nope");
    check(spec.size() == 2, "spec parse keeps valid entries, drops bad ones");

    const auto read = std::chrono::steady_clock::now();
    check(parse_keys_file_line("W 3", read, hold) && hold.vk == 0x57 &&
              hold.from.count() == 0.0 && hold.to.count() == 3.0,
          "file line hold form");
    check(parse_keys_file_line("Enter 0.2 5", read, hold) && hold.vk == 0x0D &&
              hold.from.count() == 5.0 && hold.to.count() == 5.2,
          "file line hold+after form");
    check(parse_keys_file_line("Enter", read, hold) && hold.to.count() == 0.2,
          "file line defaults to 200 ms");
    check(!parse_keys_file_line("", read, hold) && !parse_keys_file_line("Nope 1", read, hold),
          "file line rejects blank/unknown");

    // Caps: hold 60 s, after 600 s.
    check(parse_keys_file_line("W 9999 9999", read, hold) && hold.from.count() == 600.0 &&
              hold.to.count() == 660.0,
          "file line caps hold/after");

    std::fprintf(stderr, "%s\n", failures == 0 ? "ALL SCRIPTED-INPUT TESTS PASSED"
                                               : "SCRIPTED-INPUT TESTS FAILED");
    return failures == 0 ? 0 : 1;
}
