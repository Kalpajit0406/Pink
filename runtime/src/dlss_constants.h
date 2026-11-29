#pragma once
// DLSS common constants, built from what an upscale dispatch names
// (round 3, cluster A). Port of the fork's
// crates/victory-gpu/src/streamline/plan.rs:260-370 (Camera::constants,
// projection, invert), verified field-for-field against sl::Constants in
// the fetched Streamline 2.14.16 headers (include/sl_consts.h:182-258):
// cameraViewToClip, clipToCameraView, clipToLensClip, clipToPrevClip,
// prevClipToClip, jitterOffset, mvecScale, cameraPinholeOffset,
// cameraPos/Up/Right/Fwd, cameraNear/Far/FOV/AspectRatio,
// motionVectorsInvalidValue, depthInverted, cameraMotionIncluded,
// motionVectors3D, reset, orthographicProjection, motionVectorsDilated,
// motionVectorsJittered, minRelativeLinearDepthObjectSeparation (= 40.0).
//
// No camera matrices come from the title: the projection is built from
// FOV + aspect + depth range (left-handed, inverted-depth aware,
// infinite-far handling); clip-to-previous-clip matrices are identity
// and the camera stands at the origin, because camera motion is already
// in the motion vectors (fork plan.rs, same section).
//
// ONE DELIBERATE DEVIATION FROM THE FORK: the fork reorders the
// near/far planes only on its frame-generation path
// (streamline.rs:2495, planes_in_order before constants) and builds the
// SR constants from the dispatch values as named (streamline.rs:2145).
// The title names the far plane first when its depth is inverted
// (near 10000, far 0.15 in the first dispatch the fork logged) — as
// named, the projection is an endless range from 10000 on (fork's own
// plan.rs test documents exactly that trap). Pink applies
// planes_in_order() on EVERY path before building constants: when the
// title already names them in order it is a no-op, when it names them
// far-first it fixes the projection. If a Dell run ever shows a title
// that genuinely wants the as-named order, this is the one line to
// revisit — the test pins the far-first case.
//
// SPDX-License-Identifier: MIT

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>

#include "dlss_ffx.h"

namespace leonida {

using DlssMat4 = std::array<std::array<float, 4>, 4>;

inline DlssMat4 dlss_identity_mat() {
    return {{{{1.0f, 0.0f, 0.0f, 0.0f}},
             {{0.0f, 1.0f, 0.0f, 0.0f}},
             {{0.0f, 0.0f, 1.0f, 0.0f}},
             {{0.0f, 0.0f, 0.0f, 1.0f}}}};
}

// A left-handed perspective projection in Streamline's layout (row
// vectors, rows as stored): depth 0 at `near` and 1 at `far`, or
// reversed; a far plane past 1e30 (or not finite) is at infinity.
// Degenerate inputs give the identity. (Fork plan.rs `projection`.)
inline DlssMat4 dlss_projection(float near_plane, float far_plane, float fov_y, float aspect,
                                bool inverted) {
    if (!(near_plane > 0.0f && fov_y > 0.0f && fov_y < 3.14159265358979323846f && aspect > 0.0f) ||
        std::isnan(near_plane)) {
        return dlss_identity_mat();
    }
    const float y = 1.0f / std::tan(fov_y * 0.5f);
    const float x = y / aspect;
    const bool infinite = !std::isfinite(far_plane) || far_plane > 1e30f || far_plane <= near_plane;
    float a = 0.0f;
    float b = 0.0f;
    if (!infinite && !inverted) {
        a = far_plane / (far_plane - near_plane);
        b = -near_plane * far_plane / (far_plane - near_plane);
    } else if (!infinite && inverted) {
        a = near_plane / (near_plane - far_plane);
        b = far_plane * near_plane / (far_plane - near_plane);
    } else if (infinite && !inverted) {
        a = 1.0f;
        b = -near_plane;
    } else {
        a = 0.0f;
        b = near_plane;
    }
    return {{{{x, 0.0f, 0.0f, 0.0f}},
             {{0.0f, y, 0.0f, 0.0f}},
             {{0.0f, 0.0f, a, 1.0f}},
             {{0.0f, 0.0f, b, 0.0f}}}};
}

// A 4x4 inverse by cofactors (double precision); false if singular.
// (Fork plan.rs `invert`.)
inline bool dlss_invert_mat(const DlssMat4& m, DlssMat4& out) {
    double a[16];
    for (int i = 0; i < 16; ++i) a[i] = static_cast<double>(m[i / 4][i % 4]);
    double inv[16] = {};
    inv[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] +
             a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    inv[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] -
             a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    inv[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] +
             a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] -
              a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
    inv[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] -
             a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
    inv[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] +
             a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
    inv[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] -
             a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
    inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] +
              a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
    inv[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] +
             a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
    inv[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] -
             a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
    inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] +
              a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
    inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] -
              a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
    inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] -
             a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
    inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] +
             a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
    inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] -
              a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
    inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] +
              a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
    const double det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
    if (det == 0.0) return false;
    for (int i = 0; i < 16; ++i) out[i / 4][i % 4] = static_cast<float>(inv[i] / det);
    return true;
}

// What an upscaling says of the camera, and of how to read its inputs.
// (Fork plan.rs `Camera`.) `near_plane`/`far_plane` are as the dispatch
// names them — which, for this title's inverted depth, is far-first.
struct DlssCamera {
    float jitter[2] = {0.0f, 0.0f};
    float motion_scale[2] = {1.0f, 1.0f};  // multiplies MVs into render pixels
    std::uint32_t render[2] = {0, 0};
    std::uint32_t output[2] = {0, 0};
    float near_plane = 0.0f;
    float far_plane = 0.0f;
    float fov_y = 0.0f;
    bool reset = false;
    std::uint32_t flags = 0;  // the context's creation flags (FFX_* above)

    bool depth_inverted() const { return (flags & kFfxUpscaleDepthInverted) != 0; }
    bool display_resolution_mvs() const {
        return (flags & kFfxUpscaleDisplayResolutionMotionVectors) != 0;
    }

    // The camera with its nearer plane as the near one. FidelityFX takes
    // the two distances in either order; Streamline's constants name them
    // as they are. A far plane at 0, or an endless (non-finite / huge)
    // far plane, is left alone — only a finite, positive, strictly
    // nearer far plane swaps.
    DlssCamera planes_in_order() const {
        DlssCamera out = *this;
        if (near_plane > far_plane && far_plane > 0.0f) {
            out.near_plane = far_plane;
            out.far_plane = near_plane;
        }
        return out;
    }

    // The size the motion vectors cover.
    void motion_size(std::uint32_t out_size[2]) const {
        if (display_resolution_mvs()) {
            out_size[0] = output[0];
            out_size[1] = output[1];
        } else {
            out_size[0] = render[0];
            out_size[1] = render[1];
        }
    }

    // Streamline's motion-vector scale: DLSS multiplies by the render
    // size itself before handing the scale to DLSS, which then gets
    // FidelityFX's scale back. (Fork plan.rs `mvec_scale`.)
    void mvec_scale(const float multiplier[2], float out_scale[2]) const {
        std::uint32_t size[2];
        motion_size(size);
        for (int i = 0; i < 2; ++i) {
            const std::uint32_t dim = size[i] > 1 ? size[i] : 1;
            out_scale[i] = motion_scale[i] * multiplier[i] / static_cast<float>(dim);
        }
    }
};

// The common constants of a frame, mirroring sl::Constants field for
// field (see the header comment). Boolean fields are plain bools here;
// the typed call layer maps them to sl::Boolean when the SDK types land.
struct DlssConstants {
    DlssMat4 camera_view_to_clip = dlss_identity_mat();
    DlssMat4 clip_to_camera_view = dlss_identity_mat();
    DlssMat4 clip_to_lens_clip = dlss_identity_mat();
    DlssMat4 clip_to_prev_clip = dlss_identity_mat();
    DlssMat4 prev_clip_to_clip = dlss_identity_mat();
    float jitter_offset[2] = {0.0f, 0.0f};
    float mvec_scale[2] = {1.0f, 1.0f};
    float camera_pinhole_offset[2] = {0.0f, 0.0f};
    float camera_pos[3] = {0.0f, 0.0f, 0.0f};
    float camera_up[3] = {0.0f, 1.0f, 0.0f};
    float camera_right[3] = {1.0f, 0.0f, 0.0f};
    float camera_fwd[3] = {0.0f, 0.0f, 1.0f};
    float camera_near = 0.0f;
    float camera_far = 0.0f;
    float camera_fov = 0.0f;
    float camera_aspect_ratio = 0.0f;
    float motion_vectors_invalid_value = 0.0f;
    bool depth_inverted = false;
    bool camera_motion_included = true;
    bool motion_vectors_3d = false;
    bool reset = false;
    bool orthographic_projection = false;
    bool motion_vectors_dilated = false;
    bool motion_vectors_jittered = false;
    float min_relative_linear_depth_object_separation = 40.0f;
};

// Build the constants for one frame. The camera is put in order first
// (see the deviation note at the top of this file): the caller passes
// the dispatch values as named.
inline DlssConstants dlss_build_constants(const DlssCamera& camera_in, const float jitter_mult[2],
                                          const float mvec_mult[2]) {
    const DlssCamera camera = camera_in.planes_in_order();
    DlssConstants out;
    const float aspect = static_cast<float>(camera.render[0] > 1 ? camera.render[0] : 1) /
                         static_cast<float>(camera.render[1] > 1 ? camera.render[1] : 1);
    out.camera_view_to_clip = dlss_projection(camera.near_plane, camera.far_plane, camera.fov_y,
                                              aspect, camera.depth_inverted());
    if (!dlss_invert_mat(out.camera_view_to_clip, out.clip_to_camera_view)) {
        out.clip_to_camera_view = dlss_identity_mat();
    }
    // clip_to_lens_clip, clip_to_prev_clip, prev_clip_to_clip stay
    // identity: no lens distortion, no previous clip (camera motion is
    // already in the motion vectors), camera at the origin.
    out.jitter_offset[0] = camera.jitter[0] * jitter_mult[0];
    out.jitter_offset[1] = camera.jitter[1] * jitter_mult[1];
    camera.mvec_scale(mvec_mult, out.mvec_scale);
    out.camera_near = camera.near_plane;
    out.camera_far = camera.far_plane;
    out.camera_fov = camera.fov_y;
    out.camera_aspect_ratio = aspect;
    out.motion_vectors_invalid_value = 0.0f;
    out.depth_inverted = camera.depth_inverted();
    out.camera_motion_included = true;
    out.motion_vectors_3d = false;
    out.reset = camera.reset;
    out.orthographic_projection = false;
    out.motion_vectors_dilated = false;
    out.motion_vectors_jittered =
        (camera.flags & kFfxUpscaleMotionVectorsJitterCancellation) != 0;
    out.min_relative_linear_depth_object_separation = 40.0f;
    return out;
}

// Parse a "x,y" multiplier pair (LEONIDA_DLSS_JITTER / LEONIDA_DLSS_MVEC).
// Exactly two finite floats, nothing else — anything else is [1,1].
// (Fork plan.rs `pair`.)
inline void dlss_parse_pair(const char* value, float out_pair[2]) {
    out_pair[0] = 1.0f;
    out_pair[1] = 1.0f;
    if (!value || !*value) return;
    char* end = nullptr;
    const float x = std::strtof(value, &end);
    if (end == value || *end != ',') return;
    const char* second = end + 1;
    while (*second == ' ' || *second == '\t') ++second;
    const float y = std::strtof(second, &end);
    if (end == second) return;
    while (*end == ' ' || *end == '\t') ++end;
    if (*end != '\0') return;
    if (!std::isfinite(x) || !std::isfinite(y)) return;
    out_pair[0] = x;
    out_pair[1] = y;
}

}  // namespace leonida
