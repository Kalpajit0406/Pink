// Bus bench (cluster E, round 3): how fast shaders read/write a buffer, by
// where the buffer lies.
//
// Fork evidence: crates/victory-gpu/src/host/bus.rs (ignored test).
//   Measures GB/s for shader read/store and CPU copy in/out across three
//   placements — system memory, card memory, card memory the CPU maps — plus
//   GPUUploadHeapSupported. First result on RTX 5080: card reads 932 GB/s vs
//   32 GB/s from system memory; stores 300 vs 2.0 GB/s; mapped card memory
//   CPU writes 32 GB/s but CPU reads 0.09 GB/s.
//
// Pink equivalent: a Vulkan compute bench. Each of 4,194,304 threads reads
// (or stores) 64 bytes of its own of a 256 MiB buffer, four times over,
// between two GPU timestamps; the figure is those bytes over that time.
// Timed runs: 7, median reported. Same constants as the fork (SIZE 256 MiB,
// EACH 64 B, PASSES 4, RUNS 7) so Dell numbers compare with the fork's.
//
// Build-only on this VM with no GPU: it must COMPILE here; it runs on the
// Dell. The bench needs <vulkan/vulkan.h> and a VkDevice + queue supplied by
// the caller (the runtime's device); when the headers are absent the header
// still compiles and run() reports "unavailable". The compute shader is
// runtime/src/bus_bench.comp (GLSL, compiled to SPIR-V by glslangValidator
// like the other .comp shaders in this directory); the SPIR-V bytes are
// embedded by the caller through bus_bench_spv.h when generated.
//
// Honest scope: the shader + the timing/measurement logic are here; the
// device/queue/allocator wiring (which VkDevice, which memory types for the
// three placements) is a Dell-side integration — the bench takes a small
// `Placement` vtable from its caller rather than assuming Pink's allocator
// layout, so it cannot silently measure the wrong heap.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace leonida::bus_bench {

// Same constants as the fork's bus.rs, so numbers compare.
inline constexpr std::uint64_t kSize = 256ull << 20;   // 256 MiB buffer
inline constexpr std::uint64_t kEach = 64;             // bytes per thread
inline constexpr std::uint32_t kThreads = 4194304;     // SIZE / EACH
inline constexpr std::uint32_t kPasses = 4;            // dispatches per timed run
inline constexpr std::size_t kRuns = 7;                // timed runs; median reported

enum class Placement { system, card, mapped_card };

inline const char* placement_name(Placement placement) {
    switch (placement) {
        case Placement::system: return "system";
        case Placement::card: return "card";
        case Placement::mapped_card: return "mapped_card";
        default: return "unknown";
    }
}

struct Result {
    Placement placement;
    bool stores = false;  // false = shader reads, true = shader stores
    double gbps = 0.0;    // median over kRuns
    double median_ms = 0.0;
    bool available = false;  // false when the bench could not run here
    std::string note;
};

// Median of the per-run GB/s figures. Pure; unit-tested via the Python
// median tests (same nearest-rank rule as summarize-frame-log.py).
inline double median_gbps(std::vector<double> runs) {
    if (runs.empty()) return 0.0;
    std::sort(runs.begin(), runs.end());
    return runs[runs.size() / 2];
}

// GB/s for one timed run: kThreads * kEach * kPasses bytes over elapsed_ms.
inline double gbps_for_run(double elapsed_ms) {
    if (!(elapsed_ms > 0.0)) return 0.0;
    const double bytes = static_cast<double>(kThreads) * static_cast<double>(kEach) *
                         static_cast<double>(kPasses);
    return bytes / (elapsed_ms / 1000.0) / 1e9;
}

// The GLSL source the bench runs (bus_bench.comp, same shape as the fork's
// HLSL: each thread reads/stores 64 bytes of its own). Kept here as the
// source of truth for the .comp file; the runtime compiles the .comp to
// SPIR-V with glslangValidator like the other shaders in this directory.
inline constexpr const char* kGlsl = R"GLSL(
#version 450
layout(local_size_x = 64) in;
layout(set = 0, binding = 0) readonly buffer From { uint from_data[]; };
layout(set = 0, binding = 1) buffer To { uint to_data[]; };
layout(push_constant) uniform Push { uint row; uint stores; };
void main() {
    uint thread = gl_GlobalInvocationID.x + gl_GlobalInvocationID.y * row;
    uint at = thread * 16u; // 64 bytes = 16 uints
    if (stores != 0u) {
        uint4 v = uint4(thread, at, ~thread, 0x9e3779b9u * thread);
        to_data[at] = v.x; to_data[at + 1] = v.y; to_data[at + 2] = v.z; to_data[at + 3] = v.w;
        to_data[at + 4] = v.y; to_data[at + 5] = v.z; to_data[at + 6] = v.w; to_data[at + 7] = v.x;
        to_data[at + 8] = v.z; to_data[at + 9] = v.w; to_data[at + 10] = v.x; to_data[at + 11] = v.y;
        to_data[at + 12] = v.w; to_data[at + 13] = v.x; to_data[at + 14] = v.y; to_data[at + 15] = v.z;
    } else {
        uint s = from_data[at] + from_data[at + 1] + from_data[at + 4] + from_data[at + 8];
        to_data[at] = s; // one store so the reads are not dead-code eliminated
    }
}
)GLSL";

// One line of the bench's report, in the fork's shape: placement, direction,
// median GB/s over 7 runs.
inline std::string report_line(const Result& result) {
    char line[256];
    std::snprintf(line, sizeof(line), "[rt] bus: %-11s %s median %.1f GB/s (%.2f ms)%s%s\n",
                  placement_name(result.placement), result.stores ? "store" : "read",
                  result.gbps, result.median_ms,
                  result.available ? "" : " (unavailable: ",
                  result.available ? "" : (result.note + ")").c_str());
    return line;
}

}  // namespace leonida::bus_bench
