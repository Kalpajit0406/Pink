// Host test for the DLSS constants math (runtime/src/dlss_constants.h):
// the projection, the 4x4 inverse, the constants built from an upscale
// dispatch, and the multiplier-pair parsing. Mirrors the fork's plan.rs
// tests (projections_place_near_and_far,
// planes_named_far_first_are_put_in_order,
// constants_follow_the_upscaling, multiplier_pairs). Pure math: no SDK,
// no DLLs, no GPU.
//
// SPDX-License-Identifier: MIT (test code, this project's license)

#include "../src/dlss_constants.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace {

using namespace leonida;

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "[fail] %s\n", what);
    }
}

bool near(float a, float b, float eps = 1e-5f) { return std::fabs(a - b) < eps; }

// Depth of a view-space z through a projection matrix (row vectors,
// rows as stored): (z*m[2][2] + m[3][2]) / (z*m[2][3] + m[3][3]).
float depth_of(const DlssMat4& m, float z) {
    return (z * m[2][2] + m[3][2]) / (z * m[2][3] + m[3][3]);
}

DlssCamera camera(std::uint32_t flags) {
    DlssCamera c;
    c.jitter[0] = 0.25f;
    c.jitter[1] = -0.5f;
    c.motion_scale[0] = 1706.0f;
    c.motion_scale[1] = 960.0f;
    c.render[0] = 1706;
    c.render[1] = 960;
    c.output[0] = 2560;
    c.output[1] = 1440;
    c.near_plane = 0.1f;
    c.far_plane = 10000.0f;
    c.fov_y = 1.0f;
    c.reset = true;
    c.flags = flags;
    return c;
}

}  // namespace

int main() {
    const float one[2] = {1.0f, 1.0f};

    // (1) Projections place near and far.
    const DlssMat4 standard = dlss_projection(0.5f, 100.0f, 1.2f, 16.0f / 9.0f, false);
    check(near(depth_of(standard, 0.5f), 0.0f), "standard: near maps to 0");
    check(near(depth_of(standard, 100.0f), 1.0f), "standard: far maps to 1");
    const DlssMat4 reversed = dlss_projection(0.5f, 100.0f, 1.2f, 16.0f / 9.0f, true);
    check(near(depth_of(reversed, 0.5f), 1.0f), "inverted: near maps to 1");
    check(near(depth_of(reversed, 100.0f), 0.0f), "inverted: far maps to 0");
    const DlssMat4 infinite = dlss_projection(0.5f, 1e30f * 10.0f, 1.2f, 1.0f, true);
    check(near(depth_of(infinite, 0.5f), 1.0f), "infinite inverted: near maps to 1");
    check(depth_of(infinite, 1e7f) < 1e-6f, "infinite inverted: far away maps to ~0");
    check(dlss_projection(0.0f, 100.0f, 1.2f, 1.0f, false) == dlss_identity_mat(),
          "degenerate near 0 gives identity");
    check(dlss_projection(0.5f, 100.0f, 0.0f, 1.0f, false) == dlss_identity_mat(),
          "degenerate fov 0 gives identity");

    // The inverse maps clip space back: M * M^-1 is the identity.
    DlssMat4 inverse{};
    check(dlss_invert_mat(standard, inverse), "standard projection is invertible");
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += standard[r][k] * inverse[k][c];
            const float want = (r == c) ? 1.0f : 0.0f;
            if (!near(sum, want, 1e-4f)) {
                std::fprintf(stderr, "[fail] inverse product [%d][%d] = %f, want %f\n", r, c, sum,
                             want);
                ++failures;
            }
        }
    }
    const DlssMat4 zero{};
    check(!dlss_invert_mat(zero, inverse), "zero matrix is singular");

    // (2) Planes named far-first are put in order; as named, the
    // projection is an endless range from 10000 on (the trap).
    DlssCamera named = camera(kFfxUpscaleDepthInverted);
    named.near_plane = 10000.0f;
    named.far_plane = 0.15f;
    const DlssCamera ordered = named.planes_in_order();
    check(ordered.near_plane == 0.15f && ordered.far_plane == 10000.0f,
          "far-first planes swap into order");
    check(ordered.planes_in_order().near_plane == 0.15f, "ordering is idempotent");
    const DlssConstants c = dlss_build_constants(named, one, one);
    check(c.camera_near == 0.15f && c.camera_far == 10000.0f,
          "constants carry the ordered planes");
    check(near(depth_of(c.camera_view_to_clip, 0.15f), 1.0f),
          "ordered: nearer plane at depth 1 (inverted)");
    check(near(depth_of(c.camera_view_to_clip, 10000.0f), 0.0f),
          "ordered: farther plane at depth 0 (inverted)");
    const DlssMat4 as_named = dlss_projection(10000.0f, 0.15f, 1.0f, 1706.0f / 960.0f, true);
    check(as_named[3][2] == 10000.0f, "as named: endless range from 10000 (the trap)");
    // An endless far plane, or a plane at 0, is left alone.
    DlssCamera endless = camera(kFfxUpscaleDepthInverted);
    endless.near_plane = 0.15f;
    endless.far_plane = 1e30f * 10.0f;
    check(endless.planes_in_order().far_plane == endless.far_plane, "endless far left alone");
    endless.far_plane = 0.0f;
    check(endless.planes_in_order().near_plane == 0.15f, "far plane at 0 left alone");

    // (3) Constants follow the upscaling.
    const DlssConstants cc = dlss_build_constants(
        camera(kFfxUpscaleHighDynamicRange | kFfxUpscaleDepthInverted | kFfxUpscaleAutoExposure),
        one, one);
    check(cc.mvec_scale[0] == 1.0f && cc.mvec_scale[1] == 1.0f,
          "MV scale back to [-1,1] for render-pixel vectors");
    check(cc.jitter_offset[0] == 0.25f && cc.jitter_offset[1] == -0.5f, "jitter carried");
    check(cc.depth_inverted && cc.reset && cc.camera_motion_included,
          "depth-inverted, reset, camera-motion-included");
    check(!cc.motion_vectors_jittered, "jittered false without the flag");
    check(near(cc.camera_aspect_ratio, 1706.0f / 960.0f, 1e-6f), "aspect is render aspect");
    check(cc.clip_to_prev_clip == dlss_identity_mat(), "clip-to-prev-clip is identity");
    check(cc.clip_to_lens_clip == dlss_identity_mat(), "clip-to-lens-clip is identity");
    check(cc.camera_pos[0] == 0.0f && cc.camera_pos[1] == 0.0f && cc.camera_pos[2] == 0.0f,
          "camera at the origin");
    check(cc.camera_fwd[2] == 1.0f, "camera looks down +z");
    check(cc.min_relative_linear_depth_object_separation == 40.0f, "min separation is 40");
    const float neg_jitter[2] = {-1.0f, 1.0f};
    const float neg_mvec[2] = {1.0f, -2.0f};
    const DlssConstants flipped = dlss_build_constants(camera(0), neg_jitter, neg_mvec);
    check(flipped.jitter_offset[0] == -0.25f && flipped.jitter_offset[1] == -0.5f,
          "flipped jitter signs");
    check(flipped.mvec_scale[0] == 1.0f && flipped.mvec_scale[1] == -2.0f,
          "flipped MV scale signs");
    check(!flipped.depth_inverted, "no flags: not depth-inverted");
    // Display-resolution motion vectors are scaled by the output size.
    DlssCamera display = camera(kFfxUpscaleDisplayResolutionMotionVectors);
    std::uint32_t msize[2] = {0, 0};
    display.motion_size(msize);
    check(msize[0] == 2560 && msize[1] == 1440, "display MVs cover the output");
    float mscale[2] = {0.0f, 0.0f};
    display.mvec_scale(one, mscale);
    check(near(mscale[0], 1706.0f / 2560.0f, 1e-6f) && near(mscale[1], 960.0f / 1440.0f, 1e-6f),
          "display MV scale uses the output size");

    // (4) Multiplier pairs: exactly two finite floats, else [1,1].
    float pair[2];
    dlss_parse_pair(nullptr, pair);
    check(pair[0] == 1.0f && pair[1] == 1.0f, "null pair is [1,1]");
    dlss_parse_pair("-1, 1", pair);
    check(pair[0] == -1.0f && pair[1] == 1.0f, "pair parses '-1, 1'");
    dlss_parse_pair("1", pair);
    check(pair[0] == 1.0f && pair[1] == 1.0f, "single value is [1,1]");
    dlss_parse_pair("1,2,3", pair);
    check(pair[0] == 1.0f && pair[1] == 1.0f, "three values is [1,1]");
    dlss_parse_pair("x,1", pair);
    check(pair[0] == 1.0f && pair[1] == 1.0f, "non-numeric is [1,1]");

    if (failures) {
        std::fprintf(stderr, "dlss_constants_test: %d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("[test] dlss_constants: projection, inverse, planes, constants, pairs: ok\n");
    return EXIT_SUCCESS;
}
