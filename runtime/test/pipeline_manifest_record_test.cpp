// Offline pipeline manifest v2 (item 3): a fully-filled RecordedPipeline round-trips through
// to_json() and parse() field for field (floats included), a v1 line (no "v") and garbage are
// refused, and read_manifest_file counts the skipped lines. No GPU, no title: pure stdlib.
#include "../src/pipeline_manifest_record.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace {
using namespace leonida::offline;

int failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

RecordedPipeline full_record() {
    RecordedPipeline p;
    p.type = "graphics";
    p.key = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    p.stages = {"aa11", "bb22", "cc33"};
    p.stage_names = {"lib_vs_0001", "lib_gs_0002", "lib_ps_0003"};
    p.stage_fspx = {0, 1, 0};
    p.rtv_formats = {28, 71, 0, 0, 0, 0, 0, 0};
    p.dsv_format = 45;
    p.sample_count = 4;
    p.topology = 4;
    p.blend_mask = 0x5;
    p.depth_enable = true;
    p.depth_write = true;
    p.depth_func = 3;
    p.cull_mode = 2;
    p.seen_count = 17;
    p.compile_us = 123456;
    p.mesh = true;
    p.lazy = true;
    p.rect_capable = true;
    p.depth24 = true;
    p.f16_linked = true;
    p.rgba4_mask = 0x3;
    p.dual_source = true;
    p.subgroup_sizes = {32, 0, 64};
    p.input_elements = {{"POSITION", 0, 2, 0, 0, 0, 0},
                        {"TEXCOORD", 1, 28, 1, 12, 1, 1},
                        {"NORMAL", 0, 2, 0, 0xffffffffu, 0, 0}};
    p.fill_mode = 3;
    p.front_counter_clockwise = true;
    p.depth_bias = -3;
    p.depth_bias_clamp = 0.5f;
    p.slope_scaled_depth_bias = 1.25f;
    p.depth_clip_enable = true;
    p.multisample_enable = true;
    p.antialiased_line_enable = false;
    p.forced_sample_count = 8;
    p.conservative_raster = 1;
    p.alpha_to_coverage = true;
    p.independent_blend = true;
    for (std::size_t i = 0; i < p.blends.size(); ++i) {
        BlendRT& r = p.blends[i];
        r.blend_enable = static_cast<std::uint32_t>(i % 2);
        r.logic_op_enable = 1;
        r.src_blend = 2;
        r.dest_blend = 3;
        r.blend_op = 4;
        r.src_blend_alpha = 5;
        r.dest_blend_alpha = 6;
        r.blend_op_alpha = 7;
        r.logic_op = 8;
        r.write_mask = 0xf;
    }
    p.stencil_enable = true;
    p.stencil_read_mask = 0xaa;
    p.stencil_write_mask = 0x55;
    p.front = {1, 2, 3, 4};
    p.back = {5, 6, 7, 8};
    p.sample_quality = 1;
    p.sample_mask = 0xffffff;
    p.strip_cut = 2;
    p.node_mask = 1;
    p.flags = 1;
    return p;
}

void round_trips() {
    const RecordedPipeline want = full_record();
    RecordedPipeline got;
    check(RecordedPipeline::parse(want.to_json(), got), "v2 line parses");
    check(got.type == want.type && got.key == want.key, "type/key round-trip");
    check(got.stages == want.stages, "stage hashes round-trip (slot order)");
    check(got.stage_names == want.stage_names, "stage names round-trip");
    check(got.stage_fspx == want.stage_fspx, "stage fspx flags round-trip");
    check(got.rtv_formats == want.rtv_formats, "rtv formats round-trip");
    check(got.dsv_format == want.dsv_format && got.sample_count == want.sample_count &&
              got.topology == want.topology && got.blend_mask == want.blend_mask &&
              got.depth_enable == want.depth_enable && got.depth_write == want.depth_write &&
              got.depth_func == want.depth_func && got.cull_mode == want.cull_mode &&
              got.seen_count == want.seen_count && got.compile_us == want.compile_us,
          "scalar fields round-trip");
    check(got.mesh == want.mesh && got.lazy == want.lazy && got.rect_capable == want.rect_capable &&
              got.depth24 == want.depth24 && got.f16_linked == want.f16_linked &&
              got.rgba4_mask == want.rgba4_mask && got.dual_source == want.dual_source,
          "generated flags round-trip");
    check(got.subgroup_sizes == want.subgroup_sizes, "subgroup sizes round-trip");
    check(got.input_elements.size() == want.input_elements.size(), "input element count round-trip");
    bool input_ok = got.input_elements.size() == want.input_elements.size();
    for (std::size_t i = 0; input_ok && i < want.input_elements.size(); ++i) {
        const InputElement& a = got.input_elements[i];
        const InputElement& b = want.input_elements[i];
        input_ok = a.semantic == b.semantic && a.index == b.index && a.format == b.format &&
                   a.slot == b.slot && a.offset == b.offset && a.slot_class == b.slot_class &&
                   a.step_rate == b.step_rate;
    }
    check(input_ok, "input elements round-trip (incl. APPEND_ALIGNED_ELEMENT 0xffffffff)");
    check(got.fill_mode == want.fill_mode && got.front_counter_clockwise == want.front_counter_clockwise &&
              got.depth_bias == want.depth_bias && got.depth_bias_clamp == want.depth_bias_clamp &&
              got.slope_scaled_depth_bias == want.slope_scaled_depth_bias &&
              got.depth_clip_enable == want.depth_clip_enable &&
              got.multisample_enable == want.multisample_enable &&
              got.antialiased_line_enable == want.antialiased_line_enable &&
              got.forced_sample_count == want.forced_sample_count &&
              got.conservative_raster == want.conservative_raster,
          "rasterizer fields round-trip (floats included)");
    check(got.alpha_to_coverage == want.alpha_to_coverage &&
              got.independent_blend == want.independent_blend,
          "blend enables round-trip");
    bool blends_ok = true;
    for (std::size_t i = 0; i < want.blends.size(); ++i) {
        const BlendRT& a = got.blends[i];
        const BlendRT& b = want.blends[i];
        blends_ok = blends_ok && a.blend_enable == b.blend_enable && a.logic_op_enable == b.logic_op_enable &&
                    a.src_blend == b.src_blend && a.dest_blend == b.dest_blend && a.blend_op == b.blend_op &&
                    a.src_blend_alpha == b.src_blend_alpha && a.dest_blend_alpha == b.dest_blend_alpha &&
                    a.blend_op_alpha == b.blend_op_alpha && a.logic_op == b.logic_op &&
                    a.write_mask == b.write_mask;
    }
    check(blends_ok, "all 8 per-RT blends round-trip");
    check(got.stencil_enable == want.stencil_enable && got.stencil_read_mask == want.stencil_read_mask &&
              got.stencil_write_mask == want.stencil_write_mask && got.front.fail == want.front.fail &&
              got.front.depth_fail == want.front.depth_fail && got.front.pass == want.front.pass &&
              got.front.func == want.front.func && got.back.fail == want.back.fail &&
              got.back.depth_fail == want.back.depth_fail && got.back.pass == want.back.pass &&
              got.back.func == want.back.func,
          "stencil faces round-trip");
    check(got.sample_quality == want.sample_quality && got.sample_mask == want.sample_mask &&
              got.strip_cut == want.strip_cut && got.node_mask == want.node_mask && got.flags == want.flags,
          "sample/strip/node/flags round-trip");
}

void refuses_v1_and_garbage() {
    RecordedPipeline out;
    // A v1 line: the old lossy format (no "v" field). It must not parse as a recipe.
    check(!RecordedPipeline::parse(
              R"({"type":"graphics","key":"abc","stages":["aa"],"rtv":[28],"dsv":45,"samples":1,"topology":4,"blend":1,"depth_enable":1,"depth_write":1,"depth_func":3,"cull":2,"seen":1,"compile_us":0})",
              out),
          "v1 line (no v field) is refused");
    check(!RecordedPipeline::parse("not json at all", out), "garbage is refused");
    check(!RecordedPipeline::parse("", out), "empty line is refused");
    check(!RecordedPipeline::parse(R"({"v":2,"type":"graphics"})", out), "v2 line without a key is refused");
    check(!RecordedPipeline::parse(R"({"v":3,"type":"graphics","key":"abc"})", out),
          "a future version is refused");
    // A compute record parses (it carries only the cs hash; the graphics consume side ignores it).
    RecordedPipeline compute;
    compute.type = "compute";
    compute.key = "deadbeef";
    compute.stages = {"ff00"};
    compute.compile_us = 42;
    RecordedPipeline back;
    check(RecordedPipeline::parse(compute.to_json(), back) && back.type == "compute" &&
              back.key == "deadbeef" && back.stages.size() == 1 && back.stages[0] == "ff00" &&
              back.compile_us == 42,
          "compute record round-trips");
}

void reads_a_file() {
    namespace fs = std::filesystem;
    const fs::path path = fs::temp_directory_path() / "pink_manifest_record_test.manifest";
    {
        std::ofstream file(path, std::ios::trunc);
        file << full_record().to_json() << "\n";
        file << "\n";  // blank lines are skipped, not counted
        file << R"({"type":"graphics","key":"old","stages":[]})" << "\n";  // v1: skipped
        RecordedPipeline compute;
        compute.type = "compute";
        compute.key = "c0ffee";
        compute.stages = {"12"};
        file << compute.to_json() << "\n";
    }
    std::vector<RecordedPipeline> records;
    std::size_t skipped = 0;
    const std::size_t parsed = read_manifest_file(path, records, skipped);
    check(parsed == 2 && records.size() == 2, "two v2 records parsed from the file");
    check(skipped == 1, "one v1 line skipped");
    check(records.size() == 2 && records[0].type == "graphics" && records[1].type == "compute",
          "record types in file order");
    std::error_code ec;
    fs::remove(path, ec);
    std::vector<RecordedPipeline> none;
    std::size_t skipped2 = 0;
    check(read_manifest_file(path, none, skipped2) == 0 && none.empty(),
          "a missing file parses as zero records");
}

}  // namespace

int main() {
    round_trips();
    refuses_v1_and_garbage();
    reads_a_file();
    if (failures) return 1;
    std::printf("pipeline_manifest_record_test: passed\n");
    return 0;
}
