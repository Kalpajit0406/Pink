#pragma once
// Offline Pipeline Manifest Recorder (Milestone O4)
// Records distinct graphics and compute pipeline states during gameplay under LEONIDA_PIPE_RECORD=1.
// Emits pipelines.manifest in line-delimited JSON (JSONL) for offline pre-warming.
// Section 7.2 of OFFLINE_PIPELINE_SPEC.md.
//
// Format v2 (item 3): the v1 manifest was lossy — it recorded only stage hashes (of the raw DXBC,
// not the FSSM program create_graphics resolves by), one blend bit per RT, and no input layout,
// rasterizer, depth/stencil faces, subgroup requests or stage identities, so no reader could
// rebuild the pipeline. v2 records the FULL graphics recipe: the stage identities create_graphics
// resolves to (entry name + the FSSM/FSPX hash it looked up by, in stage-table slot order
// VS/MS, GS, PS), the generated-stage flags, the per-stage subgroup requests, the eager-build
// time, and every D3D12_GRAPHICS_PIPELINE_STATE_DESC field create_graphics consumes (input
// layout, full rasterizer, full per-RT blend, full depth/stencil, sample desc/mask, strip cut,
// NodeMask, flags). The root signature is deliberately absent: the Vulkan pipeline layout is
// built from the stages' push-constant stages + the bindless set, not from the D3D12 root
// signature. HS/DS/StreamOutput are absent too: create_graphics refuses them, so a recorded
// PSO never has them. The consume side (gta6rt --precompile-pipelines --graphics) reads v2
// only; a v1 line (no "v" field) is skipped, not guessed at. A manifest is a local cache:
// re-record after a translator or driver change, and the journal key (not the manifest key)
// decides whether a precompiled pipeline is reused.

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "shader_library.h"  // leonida::Json / JsonReader, for the manifest reader

namespace leonida::offline {

// The manifest format version written by to_json(). A reader refuses anything else.
inline constexpr std::uint32_t manifest_version = 2;

struct InputElement {
    std::string semantic;  // e.g. "POSITION"
    std::uint32_t index = 0;
    std::uint32_t format = 0;  // DXGI_FORMAT
    std::uint32_t slot = 0;
    std::uint32_t offset = 0;  // bytes, or D3D12_APPEND_ALIGNED_ELEMENT
    std::uint32_t slot_class = 0;  // D3D12_INPUT_CLASSIFICATION
    std::uint32_t step_rate = 0;
};

struct BlendRT {
    std::uint32_t blend_enable = 0;
    std::uint32_t logic_op_enable = 0;
    std::uint32_t src_blend = 0;
    std::uint32_t dest_blend = 0;
    std::uint32_t blend_op = 0;
    std::uint32_t src_blend_alpha = 0;
    std::uint32_t dest_blend_alpha = 0;
    std::uint32_t blend_op_alpha = 0;
    std::uint32_t logic_op = 0;
    std::uint32_t write_mask = 0;
};

struct StencilFace {
    std::uint32_t fail = 0;        // D3D12_STENCIL_OP
    std::uint32_t depth_fail = 0;  // D3D12_STENCIL_OP
    std::uint32_t pass = 0;        // D3D12_STENCIL_OP
    std::uint32_t func = 0;        // D3D12_COMPARISON_FUNC
};

struct RecordedPipeline {
    std::string type;               // "graphics" or "compute"
    std::string key;                // unique identification string (the PSO key)
    // Stage identities, in stage-table slot order (VS or MS, GS, PS); "" where the slot is absent.
    // `stages` is the hash create_graphics resolved the stage by (FSSM program SHA-256, or the raw
    // bytes' SHA-256 for a bare FSPX program); `stage_fspx` says which. The v1 `stages` (raw DXBC
    // hashes, in VS/PS/GS order) could not drive a lookup and are not written any more.
    std::vector<std::string> stages;
    std::array<std::string, 3> stage_names{};
    std::array<std::uint32_t, 3> stage_fspx{};
    std::vector<uint32_t> rtv_formats;
    uint32_t dsv_format = 0;
    uint32_t sample_count = 1;
    uint32_t topology = 0;  // D3D12_PRIMITIVE_TOPOLOGY_TYPE
    uint32_t blend_mask = 0;  // one BlendEnable bit per RT (kept from v1; `blends` below is authoritative)
    bool depth_enable = false;
    bool depth_write = false;
    uint32_t depth_func = 0;  // D3D12_COMPARISON_FUNC
    uint32_t cull_mode = 0;   // D3D12_CULL_MODE
    uint64_t seen_count = 1;
    uint64_t compile_us = 0;  // eager-build time (0 for a lazy pipeline: built at its first draw)
    // What create_graphics derived from the stages (the consume side rebuilds the pipeline from the
    // entries + the desc, so these are recorded for the journal key and for diagnostics, not for
    // reconstruction — except `mesh`, which selects the MS stage table).
    bool mesh = false;
    bool lazy = false;
    bool rect_capable = false;
    bool depth24 = false;  // a D24 fragment patch was applied
    bool f16_linked = false;
    uint32_t rgba4_mask = 0;
    bool dual_source = false;
    std::array<std::uint32_t, 3> subgroup_sizes{};  // requiredSubgroupSize per stage slot, 0 = none
    // The D3D12 desc, field by field (everything create_graphics consumes).
    std::vector<InputElement> input_elements;
    uint32_t fill_mode = 0;  // D3D12_FILL_MODE
    bool front_counter_clockwise = false;
    float depth_bias = 0;
    float depth_bias_clamp = 0;
    float slope_scaled_depth_bias = 0;
    bool depth_clip_enable = false;
    bool multisample_enable = false;
    bool antialiased_line_enable = false;
    uint32_t forced_sample_count = 0;
    uint32_t conservative_raster = 0;  // D3D12_CONSERVATIVE_RASTERIZATION_MODE
    bool alpha_to_coverage = false;
    bool independent_blend = false;
    std::array<BlendRT, 8> blends{};
    bool stencil_enable = false;
    uint32_t stencil_read_mask = 0;
    uint32_t stencil_write_mask = 0;
    StencilFace front{};
    StencilFace back{};
    uint32_t sample_quality = 0;
    uint32_t sample_mask = 0;
    uint32_t strip_cut = 0;  // D3D12_INDEX_BUFFER_STRIP_CUT_VALUE
    uint32_t node_mask = 0;
    uint32_t flags = 0;  // D3D12_PIPELINE_STATE_FLAGS
    // Round 3 (#18/#20): the fingerprint the pipeline was made for — the
    // translator fingerprint (translation_sources.sha256 text), the program
    // path, and the GPU name. Optional: "" when the recorder does not know
    // them (an older writer, or a record made before the fingerprint was
    // wired in). A reader ignores unknown fields, so the manifest version
    // does NOT change; a record whose fingerprint differs from the current
    // run is a stale record for warm purposes, not a corrupt one.
    std::string translator_fingerprint;
    std::string exe_path;
    std::string gpu_name;

    std::string to_json() const {
        const auto esc = [](const std::string& s) {
            std::string out;
            for (const char c : s) {
                if (c == '"' || c == '\\') out += '\\';
                out += c;
            }
            return out;
        };
        const auto fnum = [](float v) {
            if (!std::isfinite(v)) v = 0;
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%.9g", double(v));
            return std::string(buf);
        };
        const auto b = [](bool v) { return v ? "1" : "0"; };
        std::ostringstream ss;
        ss << "{\"v\":" << manifest_version << ",\"type\":\"" << type << "\",\"key\":\"" << esc(key)
           << "\",\"stages\":[";
        for (std::size_t i = 0; i < stages.size(); ++i)
            ss << "\"" << esc(stages[i]) << "\"" << (i + 1 < stages.size() ? "," : "");
        ss << "],\"names\":[";
        for (std::size_t i = 0; i < stage_names.size(); ++i)
            ss << "\"" << esc(stage_names[i]) << "\"" << (i + 1 < stage_names.size() ? "," : "");
        ss << "],\"fspx\":[";
        for (std::size_t i = 0; i < stage_fspx.size(); ++i)
            ss << stage_fspx[i] << (i + 1 < stage_fspx.size() ? "," : "");
        ss << "],\"rtv\":[";
        for (std::size_t i = 0; i < rtv_formats.size(); ++i)
            ss << rtv_formats[i] << (i + 1 < rtv_formats.size() ? "," : "");
        ss << "],\"dsv\":" << dsv_format << ",\"samples\":" << sample_count << ",\"topology\":" << topology
           << ",\"blend\":" << blend_mask << ",\"depth_enable\":" << b(depth_enable)
           << ",\"depth_write\":" << b(depth_write) << ",\"depth_func\":" << depth_func
           << ",\"cull\":" << cull_mode << ",\"seen\":" << seen_count << ",\"compile_us\":" << compile_us
           << ",\"mesh\":" << b(mesh) << ",\"lazy\":" << b(lazy) << ",\"rect_capable\":" << b(rect_capable)
           << ",\"depth24\":" << b(depth24) << ",\"f16_linked\":" << b(f16_linked)
           << ",\"rgba4_mask\":" << rgba4_mask << ",\"dual_source\":" << b(dual_source) << ",\"subgroup\":[";
        for (std::size_t i = 0; i < subgroup_sizes.size(); ++i)
            ss << subgroup_sizes[i] << (i + 1 < subgroup_sizes.size() ? "," : "");
        ss << "],\"input\":[";
        for (std::size_t i = 0; i < input_elements.size(); ++i) {
            const InputElement& e = input_elements[i];
            ss << "{\"s\":\"" << esc(e.semantic) << "\",\"i\":" << e.index << ",\"f\":" << e.format
               << ",\"slot\":" << e.slot << ",\"off\":" << e.offset << ",\"cls\":" << e.slot_class
               << ",\"step\":" << e.step_rate << "}" << (i + 1 < input_elements.size() ? "," : "");
        }
        ss << "],\"fill\":" << fill_mode << ",\"front_ccw\":" << b(front_counter_clockwise)
           << ",\"depth_bias\":" << fnum(depth_bias) << ",\"depth_bias_clamp\":" << fnum(depth_bias_clamp)
           << ",\"slope_scaled_depth_bias\":" << fnum(slope_scaled_depth_bias)
           << ",\"depth_clip_enable\":" << b(depth_clip_enable)
           << ",\"multisample_enable\":" << b(multisample_enable)
           << ",\"antialiased_line_enable\":" << b(antialiased_line_enable)
           << ",\"forced_sample_count\":" << forced_sample_count
           << ",\"conservative_raster\":" << conservative_raster
           << ",\"alpha_to_coverage\":" << b(alpha_to_coverage)
           << ",\"independent_blend\":" << b(independent_blend) << ",\"blends\":[";
        for (std::size_t i = 0; i < blends.size(); ++i) {
            const BlendRT& r = blends[i];
            ss << "{\"en\":" << r.blend_enable << ",\"logic_en\":" << r.logic_op_enable
               << ",\"src\":" << r.src_blend << ",\"dst\":" << r.dest_blend << ",\"op\":" << r.blend_op
               << ",\"src_a\":" << r.src_blend_alpha << ",\"dst_a\":" << r.dest_blend_alpha
               << ",\"op_a\":" << r.blend_op_alpha << ",\"logic\":" << r.logic_op
               << ",\"mask\":" << r.write_mask << "}" << (i + 1 < blends.size() ? "," : "");
        }
        const auto face = [&](const StencilFace& f) {
            std::ostringstream s;
            s << "{\"fail\":" << f.fail << ",\"depth_fail\":" << f.depth_fail << ",\"pass\":" << f.pass
              << ",\"func\":" << f.func << "}";
            return s.str();
        };
        ss << "],\"stencil_enable\":" << b(stencil_enable) << ",\"stencil_read_mask\":" << stencil_read_mask
           << ",\"stencil_write_mask\":" << stencil_write_mask << ",\"front\":" << face(front)
           << ",\"back\":" << face(back) << ",\"sample_quality\":" << sample_quality
           << ",\"sample_mask\":" << sample_mask << ",\"strip_cut\":" << strip_cut
           << ",\"node_mask\":" << node_mask << ",\"flags\":" << flags
           << ",\"translator_fingerprint\":\"" << esc(translator_fingerprint)
           << "\",\"exe_path\":\"" << esc(exe_path) << "\",\"gpu_name\":\"" << esc(gpu_name) << "\"}";
        return ss.str();
    }

    // Parses one JSONL line written by to_json(). False when the line is not an object, not a v2
    // record, or not a graphics/compute record: the loader skips such lines (a v1 manifest is
    // lossy and cannot drive a precompile). Missing optional fields read as their defaults.
    static bool parse(std::string_view line, RecordedPipeline& out) {
        leonida::Json root;
        if (!leonida::JsonReader(line).parse(root) || root.kind != leonida::Json::Kind::object) return false;
        const auto field = [&](std::string_view key) { return root.find(key); };
        const auto u32 = [&](std::string_view key, std::uint32_t dflt) {
            const leonida::Json* v = field(key);
            if (!v || v->kind != leonida::Json::Kind::number) return dflt;
            return static_cast<std::uint32_t>(v->number);
        };
        const auto u64 = [&](std::string_view key, std::uint64_t dflt) {
            const leonida::Json* v = field(key);
            if (!v || v->kind != leonida::Json::Kind::number) return dflt;
            return static_cast<std::uint64_t>(v->number);
        };
        const auto boolean = [&](std::string_view key, bool dflt) {
            const leonida::Json* v = field(key);
            if (!v) return dflt;
            if (v->kind == leonida::Json::Kind::boolean) return v->boolean;
            if (v->kind == leonida::Json::Kind::number) return v->number != 0;
            return dflt;
        };
        const auto f32 = [&](std::string_view key, float dflt) {
            const leonida::Json* v = field(key);
            if (!v || v->kind != leonida::Json::Kind::number) return dflt;
            return static_cast<float>(v->number);
        };
        const auto str = [&](std::string_view key) {
            const leonida::Json* v = field(key);
            return v && v->kind == leonida::Json::Kind::string ? v->string : std::string{};
        };
        const auto str_array = [&](std::string_view key, std::vector<std::string>& dst) {
            const leonida::Json* v = field(key);
            if (!v || v->kind != leonida::Json::Kind::array) return;
            dst.clear();
            for (const leonida::Json& item : v->array)
                if (item.kind == leonida::Json::Kind::string) dst.push_back(item.string);
        };
        const auto u32_array = [&](std::string_view key, std::vector<std::uint32_t>& dst) {
            const leonida::Json* v = field(key);
            if (!v || v->kind != leonida::Json::Kind::array) return;
            dst.clear();
            for (const leonida::Json& item : v->array)
                if (item.kind == leonida::Json::Kind::number)
                    dst.push_back(static_cast<std::uint32_t>(item.number));
        };
        if (u32("v", 0) != manifest_version) return false;
        RecordedPipeline p;
        p.type = str("type");
        if (p.type != "graphics" && p.type != "compute") return false;
        p.key = str("key");
        if (p.key.empty()) return false;
        str_array("stages", p.stages);
        if (const leonida::Json* names = field("names"); names && names->kind == leonida::Json::Kind::array)
            for (std::size_t i = 0; i < p.stage_names.size() && i < names->array.size(); ++i)
                if (names->array[i].kind == leonida::Json::Kind::string) p.stage_names[i] = names->array[i].string;
        if (const leonida::Json* fspx = field("fspx"); fspx && fspx->kind == leonida::Json::Kind::array)
            for (std::size_t i = 0; i < p.stage_fspx.size() && i < fspx->array.size(); ++i)
                if (fspx->array[i].kind == leonida::Json::Kind::number)
                    p.stage_fspx[i] = static_cast<std::uint32_t>(fspx->array[i].number);
        u32_array("rtv", p.rtv_formats);
        p.dsv_format = u32("dsv", 0);
        p.sample_count = u32("samples", 1);
        p.topology = u32("topology", 0);
        p.blend_mask = u32("blend", 0);
        p.depth_enable = boolean("depth_enable", false);
        p.depth_write = boolean("depth_write", false);
        p.depth_func = u32("depth_func", 0);
        p.cull_mode = u32("cull", 0);
        p.seen_count = u64("seen", 1);
        p.compile_us = u64("compile_us", 0);
        p.translator_fingerprint = str("translator_fingerprint");
        p.exe_path = str("exe_path");
        p.gpu_name = str("gpu_name");
        p.mesh = boolean("mesh", false);
        p.lazy = boolean("lazy", false);
        p.rect_capable = boolean("rect_capable", false);
        p.depth24 = boolean("depth24", false);
        p.f16_linked = boolean("f16_linked", false);
        p.rgba4_mask = u32("rgba4_mask", 0);
        p.dual_source = boolean("dual_source", false);
        if (const leonida::Json* sg = field("subgroup"); sg && sg->kind == leonida::Json::Kind::array)
            for (std::size_t i = 0; i < p.subgroup_sizes.size() && i < sg->array.size(); ++i)
                if (sg->array[i].kind == leonida::Json::Kind::number)
                    p.subgroup_sizes[i] = static_cast<std::uint32_t>(sg->array[i].number);
        if (const leonida::Json* input = field("input"); input && input->kind == leonida::Json::Kind::array) {
            for (const leonida::Json& item : input->array) {
                if (item.kind != leonida::Json::Kind::object) continue;
                InputElement e;
                const auto iu32 = [&](std::string_view key, std::uint32_t dflt) {
                    const leonida::Json* v = item.find(key);
                    return v && v->kind == leonida::Json::Kind::number ? static_cast<std::uint32_t>(v->number)
                                                                       : dflt;
                };
                const leonida::Json* s = item.find("s");
                e.semantic = s && s->kind == leonida::Json::Kind::string ? s->string : std::string{};
                e.index = iu32("i", 0);
                e.format = iu32("f", 0);
                e.slot = iu32("slot", 0);
                e.offset = iu32("off", 0);
                e.slot_class = iu32("cls", 0);
                e.step_rate = iu32("step", 0);
                p.input_elements.push_back(std::move(e));
            }
        }
        p.fill_mode = u32("fill", 0);
        p.front_counter_clockwise = boolean("front_ccw", false);
        p.depth_bias = f32("depth_bias", 0);
        p.depth_bias_clamp = f32("depth_bias_clamp", 0);
        p.slope_scaled_depth_bias = f32("slope_scaled_depth_bias", 0);
        p.depth_clip_enable = boolean("depth_clip_enable", false);
        p.multisample_enable = boolean("multisample_enable", false);
        p.antialiased_line_enable = boolean("antialiased_line_enable", false);
        p.forced_sample_count = u32("forced_sample_count", 0);
        p.conservative_raster = u32("conservative_raster", 0);
        p.alpha_to_coverage = boolean("alpha_to_coverage", false);
        p.independent_blend = boolean("independent_blend", false);
        if (const leonida::Json* blends = field("blends"); blends && blends->kind == leonida::Json::Kind::array) {
            for (std::size_t i = 0; i < p.blends.size() && i < blends->array.size(); ++i) {
                const leonida::Json& item = blends->array[i];
                if (item.kind != leonida::Json::Kind::object) continue;
                BlendRT& r = p.blends[i];
                const auto bu32 = [&](std::string_view key, std::uint32_t dflt) {
                    const leonida::Json* v = item.find(key);
                    return v && v->kind == leonida::Json::Kind::number ? static_cast<std::uint32_t>(v->number)
                                                                       : dflt;
                };
                r.blend_enable = bu32("en", 0);
                r.logic_op_enable = bu32("logic_en", 0);
                r.src_blend = bu32("src", 0);
                r.dest_blend = bu32("dst", 0);
                r.blend_op = bu32("op", 0);
                r.src_blend_alpha = bu32("src_a", 0);
                r.dest_blend_alpha = bu32("dst_a", 0);
                r.blend_op_alpha = bu32("op_a", 0);
                r.logic_op = bu32("logic", 0);
                r.write_mask = bu32("mask", 0);
            }
        }
        p.stencil_enable = boolean("stencil_enable", false);
        p.stencil_read_mask = u32("stencil_read_mask", 0);
        p.stencil_write_mask = u32("stencil_write_mask", 0);
        const auto face = [&](std::string_view key, StencilFace& f) {
            const leonida::Json* v = field(key);
            if (!v || v->kind != leonida::Json::Kind::object) return;
            const auto fu32 = [&](std::string_view k, std::uint32_t dflt) {
                const leonida::Json* w = v->find(k);
                return w && w->kind == leonida::Json::Kind::number ? static_cast<std::uint32_t>(w->number) : dflt;
            };
            f.fail = fu32("fail", 0);
            f.depth_fail = fu32("depth_fail", 0);
            f.pass = fu32("pass", 0);
            f.func = fu32("func", 0);
        };
        face("front", p.front);
        face("back", p.back);
        p.sample_quality = u32("sample_quality", 0);
        p.sample_mask = u32("sample_mask", 0);
        p.strip_cut = u32("strip_cut", 0);
        p.node_mask = u32("node_mask", 0);
        p.flags = u32("flags", 0);
        out = std::move(p);
        return true;
    }
};

// Reads a JSONL manifest (one to_json() line per record). Returns the records parsed; `skipped`
// counts the lines that were not v2 records (blank lines excluded). A missing file parses as
// zero records, not an error — the caller reports it.
inline std::size_t read_manifest_file(const std::filesystem::path& path, std::vector<RecordedPipeline>& out,
                                      std::size_t& skipped) {
    skipped = 0;
    std::ifstream file(path);
    if (!file) return 0;
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty()) continue;
        RecordedPipeline p;
        if (RecordedPipeline::parse(line, p))
            out.push_back(std::move(p));
        else
            ++skipped;
    }
    return out.size();
}

class PipelineManifestRecorder {
public:
    static PipelineManifestRecorder& instance() {
        static PipelineManifestRecorder s_instance;
        return s_instance;
    }

    PipelineManifestRecorder() {
        const char* env = std::getenv("LEONIDA_PIPE_RECORD");
        const char* env_alt = std::getenv("LEONIDA_RECORD_PIPELINES");
        enabled_ = (env && std::string_view(env) == "1") || (env_alt && std::string_view(env_alt) == "1");
        if (enabled_) {
            std::atexit([]() {
                PipelineManifestRecorder::instance().flush();
            });
        }
    }

    ~PipelineManifestRecorder() {
        if (enabled_) flush();
    }

    bool is_enabled() const { return enabled_; }

    // Records a fully-filled v2 graphics record (the caller fills it from the D3D12 desc + the
    // PipelineState's stage identities). A repeat key only bumps seen_count and adds compile_us.
    void record_graphics(const RecordedPipeline& record) {
        if (!enabled_) return;
        std::lock_guard lock(mutex_);
        auto it = pipelines_.find(record.key);
        if (it != pipelines_.end()) {
            it->second.seen_count++;
            it->second.compile_us += record.compile_us;
            return;
        }
        RecordedPipeline p = record;
        p.type = "graphics";
        pipelines_.emplace(p.key, std::move(p));
        dirty_ = true;

        if (pipelines_.size() % 100 == 0) {
            flush_locked();
        }
    }

    void record_compute(std::string_view key, std::string_view cs_hash, uint64_t compile_us) {
        if (!enabled_) return;
        std::lock_guard lock(mutex_);
        auto it = pipelines_.find(std::string(key));
        if (it != pipelines_.end()) {
            it->second.seen_count++;
            it->second.compile_us += compile_us;
            return;
        }

        RecordedPipeline p;
        p.type = "compute";
        p.key = std::string(key);
        p.stages.push_back(std::string(cs_hash));
        p.seen_count = 1;
        p.compile_us = compile_us;

        pipelines_.emplace(p.key, std::move(p));
        dirty_ = true;

        if (pipelines_.size() % 100 == 0) {
            flush_locked();
        }
    }

    // Where the manifest lives: the path the recorder writes and the precompile reads.
    // LEONIDA_MANIFEST_PATH overrides it (main.cpp --manifest sets it); otherwise a
    // pipelines.manifest next to the working directory.
    static std::filesystem::path manifest_path() {
        std::filesystem::path path = "pipelines.manifest";
        const char* custom_path = std::getenv("LEONIDA_MANIFEST_PATH");
        if (custom_path && custom_path[0]) path = custom_path;
        return path;
    }

    void flush() {
        std::lock_guard lock(mutex_);
        flush_locked();
    }

private:
    void flush_locked() {
        if (!dirty_ || pipelines_.empty()) return;

        std::ofstream file(manifest_path(), std::ios::out | std::ios::trunc);
        if (!file) return;

        for (const auto& [_, p] : pipelines_) {
            file << p.to_json() << "\n";
        }
        file.flush();
        dirty_ = false;
    }

    bool enabled_ = false;
    bool dirty_ = false;
    std::mutex mutex_;
    std::unordered_map<std::string, RecordedPipeline> pipelines_;
};

}  // namespace leonida::offline
