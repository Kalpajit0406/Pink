// Host test for GPU decompression P0 + P1 (runtime/src/dstorage_gpu_decode.h and
// runtime/src/dstorage_swizzle_mirror.h): the eligibility predicate, the mask parsing, the
// attempt/decline/fallback wiring with injected fake kernels, the consecutive-failure latch,
// the ring reserve accounting, and the swizzle kernel's indexing (the C++ mirror) byte-for-byte
// against unshuffle(). No GPU, no GLSL compiler, no Vulkan device: the kernels are CPU
// functions injected through the registry, and the GLSL syntax is verified by the Dell build.
//
// SPDX-License-Identifier: MIT (test code, this project's license)

#include "../src/dstorage_gpu_decode.h"
#include "../src/dstorage_swizzle.h"
#include "../src/dstorage_swizzle_mirror.h"
#include "../src/sotm_budget.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef _WIN32
#include <stdlib.h>
#endif

namespace {

using namespace leonida;
using namespace leonida::dstorage;

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "[fail] %s\n", what);
    }
}

void set_env(const char* name, const char* value) {
#ifdef _WIN32
    if (value) _putenv_s(name, value);
    else _putenv_s(name, "");
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

// Deterministic pseudo-random bytes (xorshift32) — the same input for the mirror and unshuffle.
void fill_pattern(std::vector<std::uint8_t>& v, std::uint32_t seed) {
    std::uint32_t s = seed ? seed : 0x9E3779B9u;
    for (auto& b : v) {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        b = static_cast<std::uint8_t>(s & 0xFFu);
    }
}

GpuDecodeRequest swizzle_request(unsigned mode, std::uint64_t size) {
    GpuDecodeRequest r;
    r.sw_mode = mode;
    r.source_size = size;
    r.destination_size = size;
    r.file_backed = true;
    return r;
}

void enable_gpu(const char* mask) {
    set_env("LEONIDA_DSTORAGE_GPU_DECODE", "1");
    set_env("LEONIDA_DSTORAGE_GPU_DECODE_MASK", mask);
    set_env("LEONIDA_DSTORAGE_GPU_DECODE_MIN_BYTES", "1024");
    set_gpu_decode_context(reinterpret_cast<void*>(0x1000), reinterpret_cast<void*>(0x2000));
}

void disable_gpu() {
    set_env("LEONIDA_DSTORAGE_GPU_DECODE", nullptr);
    set_env("LEONIDA_DSTORAGE_GPU_DECODE_MASK", nullptr);
    set_env("LEONIDA_DSTORAGE_GPU_DECODE_MIN_BYTES", nullptr);
    set_gpu_decode_context(nullptr, nullptr);
}

}  // namespace

int main() {
    // (1) The swizzle mirror matches unshuffle() byte-for-byte, all modes, several sizes.
    for (unsigned mode = 1; mode <= 4; ++mode) {
        const std::size_t group = group_size(mode);
        for (std::size_t groups : {1u, 2u, 16u}) {
            std::vector<std::uint8_t> input(group * groups), expected(group * groups),
                mirrored(group * groups);
            fill_pattern(input, 0x1234u + mode * 100u + static_cast<std::uint32_t>(groups));
            check(unshuffle(mode, input, expected), "unshuffle accepts the synthetic input");
            check(gpu_swizzle_mirror(mode, input, mirrored), "mirror accepts the synthetic input");
            check(expected == mirrored, "mirror == unshuffle (byte-for-byte)");
        }
    }
    // Invalid inputs: both refuse, identically.
    {
        std::vector<std::uint8_t> in(32768), out(32768), small(16384);
        fill_pattern(in, 7);
        check(!unshuffle(0, in, out) && !gpu_swizzle_mirror(0, in, out), "mode 0 refused by both");
        check(!unshuffle(5, in, out) && !gpu_swizzle_mirror(5, in, out), "mode 5 refused by both");
        check(!unshuffle(2, in, small) && !gpu_swizzle_mirror(2, in, small),
              "size mismatch refused by both");
        std::vector<std::uint8_t> odd(32768 + 4096);
        check(!unshuffle(1, odd, odd) && !gpu_swizzle_mirror(1, odd, odd),
              "non-multiple size refused by both");
        check(gpu_swizzle_stripe_count(1) == 3 && gpu_swizzle_stripe_count(2) == 3 &&
                  gpu_swizzle_stripe_count(3) == 5 && gpu_swizzle_stripe_count(4) == 4,
              "stripe counts are 3/3/5/4");
    }

    // (2) Mask parsing: 0b, 0x, and decimal all work; unset is 0.
    set_env("LEONIDA_DSTORAGE_GPU_DECODE_MASK", "0b101");
    check(gpu_decode_mask() == 0b101, "mask 0b101 parses");
    set_env("LEONIDA_DSTORAGE_GPU_DECODE_MASK", "0x3");
    check(gpu_decode_mask() == 3, "mask 0x3 parses");
    set_env("LEONIDA_DSTORAGE_GPU_DECODE_MASK", "2");
    check(gpu_decode_mask() == 2, "mask 2 parses");
    set_env("LEONIDA_DSTORAGE_GPU_DECODE_MASK", nullptr);
    check(gpu_decode_mask() == 0, "mask unset is 0");

    // (3) Eligibility: every condition must hold.
    enable_gpu("0b001");
    check(gpu_decode_eligible(swizzle_request(2, 65536)), "eligible swizzle request");
    check(!gpu_decode_eligible(swizzle_request(2, 512)), "too small: not eligible");
    check(!gpu_decode_eligible(swizzle_request(2, (17ull << 20))), "too big: not eligible");
    check(!gpu_decode_eligible(swizzle_request(0, 65536)), "nothing to decode: not eligible");
    check(!gpu_decode_eligible(swizzle_request(5, 65536)), "bad mode: not eligible");
    {
        GpuDecodeRequest r = swizzle_request(2, 65536);
        r.file_backed = false;
        check(!gpu_decode_eligible(r), "memory-source: not eligible");
        r = swizzle_request(2, 65536);
        r.has_pages = true;
        check(!gpu_decode_eligible(r), "page lists: not eligible");
    }
    set_gpu_decode_context(nullptr, nullptr);
    check(!gpu_decode_eligible(swizzle_request(2, 65536)), "no context: not eligible");
    set_gpu_decode_context(reinterpret_cast<void*>(0x1000), reinterpret_cast<void*>(0x2000));
    set_env("LEONIDA_DSTORAGE_GPU_DECODE", "0");
    check(!gpu_decode_eligible(swizzle_request(2, 65536)), "disabled: not eligible");
    set_env("LEONIDA_DSTORAGE_GPU_DECODE", "1");

    // (4) The attempt: a registered swizzle kernel (the mirror) decodes, the input is untouched,
    // and the output is byte-identical to the CPU decode.
    {
        gpu_decode_reset_stats();
        GpuDecodeKernels kernels;
        kernels.swizzle = [](std::span<const std::uint8_t> in, std::span<std::uint8_t> out) {
            return gpu_swizzle_mirror(2, in, out);
        };
        const GpuDecodeRequest req = swizzle_request(2, 65536);
        std::vector<std::uint8_t> input(65536), decoded(65536), expected(65536);
        std::vector<std::uint8_t> scratch_a(65536), scratch_b(65536);
        fill_pattern(input, 0xABCDEu);
        const std::vector<std::uint8_t> input_before = input;
        check(unshuffle(2, input, expected), "cpu reference decodes");
        check(try_gpu_decode(req, input, decoded, kernels, scratch_a, scratch_b),
              "gpu attempt succeeds with a registered kernel");
        check(decoded == expected, "gpu output == cpu output");
        check(input == input_before, "gpu attempt leaves the input untouched");
        check(gpu_decode_stats().successes.load() == 1, "one success counted");
    }

    // (5) Decline: the mask allows swizzle but no kernel is registered (the P0 production
    // state) — the attempt declines, the input is untouched, and the CPU path runs instead.
    {
        gpu_decode_reset_stats();
        const GpuDecodeRequest req = swizzle_request(2, 65536);
        std::vector<std::uint8_t> input(65536), decoded(65536), scratch_a(65536), scratch_b(65536);
        fill_pattern(input, 99);
        const std::vector<std::uint8_t> input_before = input;
        check(!try_gpu_decode(req, input, decoded, GpuDecodeKernels{}, scratch_a, scratch_b),
              "no kernel: attempt declines");
        check(input == input_before, "decline leaves the input untouched");
        check(gpu_decode_stats().declines.load() == 1, "one decline counted");
        check(gpu_decode_stats().fallbacks.load() == 0, "a decline is not a fallback");
    }

    // (6) A required stage with no kernel declines the whole attempt (zlib needed, only the
    // swizzle kernel registered) — no partial GPU run.
    {
        gpu_decode_reset_stats();
        GpuDecodeKernels kernels;
        kernels.swizzle = [](std::span<const std::uint8_t> in, std::span<std::uint8_t> out) {
            return gpu_swizzle_mirror(2, in, out);
        };
        GpuDecodeRequest req = swizzle_request(2, 65536);
        req.has_zlib = true;
        req.intermediate_size = 65536;
        std::vector<std::uint8_t> input(65536), decoded(65536), scratch_a(65536), scratch_b(65536);
        set_env("LEONIDA_DSTORAGE_GPU_DECODE_MASK", "0b111");
        check(!try_gpu_decode(req, input, decoded, kernels, scratch_a, scratch_b),
              "zlib required but no zlib kernel: declines");
        check(gpu_decode_stats().declines.load() == 1, "decline counted, not a failure");
        set_env("LEONIDA_DSTORAGE_GPU_DECODE_MASK", "0b001");
    }

    // (7) The stage order: a fake zlib kernel (copies input to the intermediate buffer) feeds
    // the swizzle mirror, and the result is unshuffle(zlib_fake(input)).
    {
        gpu_decode_reset_stats();
        GpuDecodeKernels kernels;
        kernels.zlib = [](std::span<const std::uint8_t> in, std::span<std::uint8_t> out) {
            if (in.size() != out.size()) return false;
            std::memcpy(out.data(), in.data(), in.size());
            return true;
        };
        kernels.swizzle = [](std::span<const std::uint8_t> in, std::span<std::uint8_t> out) {
            return gpu_swizzle_mirror(3, in, out);
        };
        GpuDecodeRequest req;
        req.has_zlib = true;
        req.sw_mode = 3;
        req.source_size = 32768;
        req.intermediate_size = 32768;
        req.destination_size = 32768;
        req.file_backed = true;
        std::vector<std::uint8_t> input(32768), decoded(32768), expected(32768);
        std::vector<std::uint8_t> scratch_a(32768), scratch_b(32768);
        fill_pattern(input, 0x55AAu);
        set_env("LEONIDA_DSTORAGE_GPU_DECODE_MASK", "0b101");
        check(try_gpu_decode(req, input, decoded, kernels, scratch_a, scratch_b),
              "zlib -> swizzle chain succeeds");
        check(unshuffle(3, input, expected), "cpu reference for the chain");
        check(decoded == expected, "chain output == cpu output (stage order is zlib, then swizzle)");
        set_env("LEONIDA_DSTORAGE_GPU_DECODE_MASK", "0b001");
    }

    // (8) Failure: a kernel that returns false falls back, the input is untouched, and 8
    // consecutive failures latch the route off (the 9th attempt declines without calling the
    // kernel at all).
    {
        gpu_decode_reset_stats();
        GpuDecodeKernels kernels;
        unsigned calls = 0;
        kernels.swizzle = [&](std::span<const std::uint8_t>, std::span<std::uint8_t>) {
            ++calls;
            return false;
        };
        const GpuDecodeRequest req = swizzle_request(2, 65536);
        std::vector<std::uint8_t> input(65536), decoded(65536), scratch_a(65536), scratch_b(65536);
        fill_pattern(input, 5);
        const std::vector<std::uint8_t> input_before = input;
        for (unsigned i = 0; i < 8; ++i)
            check(!try_gpu_decode(req, input, decoded, kernels, scratch_a, scratch_b),
                  "failing kernel falls back");
        check(calls == 8, "kernel called 8 times");
        check(gpu_decode_stats().fallbacks.load() == 8, "8 fallbacks counted");
        check(gpu_decode_stats().disabled.load(), "route latched off after 8 failures");
        check(!try_gpu_decode(req, input, decoded, kernels, scratch_a, scratch_b),
              "latched route declines");
        check(calls == 8, "latched route never calls the kernel again");
        check(input == input_before, "failures leave the input untouched");
    }

    // (9) The ring reserve: 0 leaves the ring unchanged; 32 MiB comes off the ring; a reserve
    // larger than ring - 32 MiB is clamped to the 32 MiB floor.
    {
        sotm::BudgetConfig cfg;
        cfg.ring_bytes = 128ull << 20;
        cfg.gpu_decode_reserve_bytes = 0;
        check(effective_ring_bytes(cfg) == (128ull << 20), "reserve 0: ring unchanged");
        cfg.gpu_decode_reserve_bytes = 32ull << 20;
        check(effective_ring_bytes(cfg) == (96ull << 20), "reserve 32 MiB: ring 96 MiB");
        cfg.gpu_decode_reserve_bytes = 200ull << 20;
        check(effective_ring_bytes(cfg) == (32ull << 20), "reserve clamped to the 32 MiB floor");
    }

    disable_gpu();
    gpu_decode_reset_stats();

    if (failures) {
        std::fprintf(stderr, "dstorage_gpu_decode_test: %d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("[test] dstorage_gpu_decode: P0 wiring, swizzle mirror, latch, ring reserve: ok\n");
    return EXIT_SUCCESS;
}
