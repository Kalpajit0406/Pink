// Shader-cache key audit (runtime/src/pipeline_cache_journal.h): the translator
// inputs hash deterministically and change with the fingerprint, the exe path and
// the GPU; the bad-list keeps a pipeline out until its fingerprint changes; the
// readback pre-check rejects empty and over-limit entries. CPU only, no Vulkan,
// no game data: every string below is synthetic.

#include "../src/pipeline_cache_journal.h"

#include <atomic>
#include <cstdio>
#include <filesystem>

namespace {

using namespace leonida::pipeline_journal;

std::atomic<int> failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAIL: %s\n", what);
    ++failures;
}

TranslationInputs inputs(const char* fp, const char* flags, const char* exe, const char* gpu) {
    TranslationInputs in;
    in.translator_fingerprint = fp;
    in.translator_flags = flags;
    in.exe_path = exe;
    in.gpu_name = gpu;
    return in;
}

std::uint64_t hash_of(const TranslationInputs& in) {
    Hasher h;
    hash_translation_inputs(h, in);
    return h.digest();
}

}  // namespace

int main() {
    // key_version 2: the v1 journal files are not reused (the Hasher seeds
    // with the version, so a v1 file name never matches a v2 lookup).
    check(key_version == 2, "key_version is 2");

    // The translation inputs hash deterministically.
    const TranslationInputs base = inputs("sha256:abc", "--wave64-emulate=auto", "c:\\pink\\gta6rt.exe",
                                          "NVIDIA GeForce RTX 3050 Laptop GPU");
    check(hash_of(base) == hash_of(base), "same inputs hash the same");
    check(hash_of(inputs("sha256:def", "--wave64-emulate=auto", "c:\\pink\\gta6rt.exe",
                         "NVIDIA GeForce RTX 3050 Laptop GPU")) != hash_of(base),
          "a different translator fingerprint changes the key");
    check(hash_of(inputs("sha256:abc", "--wave64-emulate=off", "c:\\pink\\gta6rt.exe",
                         "NVIDIA GeForce RTX 3050 Laptop GPU")) != hash_of(base),
          "a different translator flag set changes the key");
    check(hash_of(inputs("sha256:abc", "--wave64-emulate=auto", "d:\\other\\gta6rt.exe",
                         "NVIDIA GeForce RTX 3050 Laptop GPU")) != hash_of(base),
          "a different program path changes the key");
    check(hash_of(inputs("sha256:abc", "--wave64-emulate=auto", "c:\\pink\\gta6rt.exe",
                         "NVIDIA GeForce RTX 5070")) != hash_of(base),
          "a different GPU changes the key");
    check(hash_of(inputs("", "", "", "")) != hash_of(base), "empty inputs hash differently");

    // The fingerprint is the same four strings, hashed the same way.
    const std::uint64_t fp = journal_fingerprint("sha256:abc", "10de:2684:driver", "c:\\pink\\gta6rt.exe",
                                                 "NVIDIA GeForce RTX 3050 Laptop GPU");
    check(fp != 0, "fingerprint is non-zero");
    check(journal_fingerprint("sha256:abc", "10de:2684:driver", "c:\\pink\\gta6rt.exe",
                              "NVIDIA GeForce RTX 3050 Laptop GPU") == fp,
          "same fingerprint inputs give the same fingerprint");
    check(journal_fingerprint("sha256:abc", "10de:2684:driver", "d:\\other\\gta6rt.exe",
                              "NVIDIA GeForce RTX 3050 Laptop GPU") != fp,
          "a different program path changes the fingerprint");
    check(journal_fingerprint("sha256:abc", "10de:2684:driver", "c:\\pink\\gta6rt.exe",
                              "NVIDIA GeForce RTX 5070") != fp,
          "a different card changes the fingerprint");

    // The bad-list: a pipeline stays out until its fingerprint changes.
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "leonida_journal_key_test";
    std::error_code ec;
    fs::remove_all(dir, ec);
    const std::uint64_t key = 0x0123456789abcdefull;
    check(!bad_list_contains(dir, key, fp), "empty bad-list contains nothing");
    append_bad_list(dir, key, fp, "compiler crash");
    check(bad_list_contains(dir, key, fp), "appended entry is contained");
    check(!bad_list_contains(dir, key, fp + 1), "a changed fingerprint is not contained");
    check(!bad_list_contains(dir, key + 1, fp), "a different key is not contained");
    append_bad_list(dir, key + 1, fp, "hang");
    check(bad_list_contains(dir, key + 1, fp), "a second entry appends");
    check(bad_list_contains(dir, key, fp), "the first entry survives the append");
    fs::remove_all(dir, ec);

    // The readback pre-check: non-empty and within the read limit reads back.
    const char bytes[16] = {};
    check(!entry_reads_back(nullptr, 0), "null entry does not read back");
    check(!entry_reads_back(bytes, 0), "empty entry does not read back");
    check(entry_reads_back(bytes, sizeof(bytes)), "a small entry reads back");
    check(!entry_reads_back(bytes, entry_read_limit + 1), "an over-limit entry does not read back");

    if (failures) std::printf("%d failures\n", failures.load());
    return failures.load();
}
