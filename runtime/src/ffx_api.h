// The subset of the public FidelityFX API (SDK 2.4.0) that the production ffxDispatch hook
// needs: the dispatch-descriptor header, the upscale dispatch descriptor, and the dispatch
// function type. Written out from Kits/FidelityFX/api/include/ffx_api.h,
// api/include/ffx_api_types.h and upscalers/include/ffx_upscale.h
// (https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK, commit 7539ae8 "AMD FSR SDK
// 2.4.0"). Those headers carry the MIT license below. Only declarations are here: no AMD code,
// and nothing from the game's DLL.
//
// The field order below was checked against the SDK headers (not copied from the test's
// ffx_api_min.h, though it agrees with it): ffxDispatchDescUpscale runs header, commandList,
// color, depth, motionVectors, exposure, reactive, transparencyAndComposition, output,
// jitterOffset, motionVectorScale, renderSize, upscaleSize, enableSharpening, sharpness,
// frameTimeDelta, preExposure, reset, cameraNear, cameraFar, cameraFovAngleVertical,
// viewSpaceToMetersFactor, flags; ffxDispatch is TWO arguments (context, desc) — the SDK v2
// API has no allocation-callbacks parameter on dispatch (only Create/Destroy take one).
//
// This lives in namespace leonida::ffx, NOT namespace ffx: the test harness has its own copy
// (runtime/test/ffx_api_min.h, namespace ffx), and the two must never be included in one
// translation unit under the same namespace. Production code includes this header; tests of
// production code include this header too.
//
// Copyright (C) 2026 Advanced Micro Devices, Inc.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
// documentation files (the "Software"), to deal in the Software without restriction, including without limitation
// the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and
// to permit persons to whom the Software is furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all copies or substantial portions of
// the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
// THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
// CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
// IN THE SOFTWARE.
#pragma once

#include <cstdint>

namespace leonida::ffx {

using ReturnCode = std::uint32_t;
using StructType = std::uint64_t;
using Context = void*;

enum : ReturnCode {
    RETURN_OK = 0,
    RETURN_ERROR = 1,
    RETURN_ERROR_UNKNOWN_DESCTYPE = 2,
    RETURN_ERROR_RUNTIME_ERROR = 3,
    RETURN_NO_PROVIDER = 4,
    RETURN_ERROR_MEMORY = 5,
    RETURN_ERROR_PARAMETER = 6,
    RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE = 7,
};

constexpr std::uint32_t EFFECT_MASK = 0x00ff0000u;
constexpr std::uint32_t EFFECT_ID_UPSCALE = 0x00010000u;

constexpr StructType effect_sub_id(std::uint32_t effect, std::uint32_t sub) {
    return (effect & EFFECT_MASK) | (sub & ~EFFECT_MASK);
}

struct Header {
    StructType type;
    Header* pNext;
};

struct Dimensions2D {
    std::uint32_t width;
    std::uint32_t height;
};

struct FloatCoords2D {
    float x;
    float y;
};

// ffx_api_types.h: FfxApiResourceDescription / FfxApiResource.
struct ResourceDescription {
    std::uint32_t type;
    std::uint32_t format;
    std::uint32_t width;   // or size, for a buffer
    std::uint32_t height;  // or stride
    std::uint32_t depth;   // or alignment
    std::uint32_t mipCount;
    std::uint32_t flags;
    std::uint32_t usage;
};

struct Resource {
    void* resource;  // ID3D12Resource*
    ResourceDescription description;
    std::uint32_t state;
};

enum : std::uint32_t {
    SURFACE_FORMAT_R16G16B16A16_FLOAT = 4,
    SURFACE_FORMAT_R16G16_FLOAT = 18,
    SURFACE_FORMAT_R32_FLOAT = 28,
};
enum : std::uint32_t { RESOURCE_TYPE_TEXTURE2D = 2 };

// ffx_upscale.h: FFX_API_DISPATCH_DESC_TYPE_UPSCALE, ffxDispatchDescUpscale.
constexpr StructType DISPATCH_DESC_TYPE_UPSCALE = effect_sub_id(EFFECT_ID_UPSCALE, 0x01);
struct DispatchDescUpscale {
    Header header;
    void* commandList;
    Resource color;
    Resource depth;
    Resource motionVectors;
    Resource exposure;
    Resource reactive;
    Resource transparencyAndComposition;
    Resource output;
    FloatCoords2D jitterOffset;
    FloatCoords2D motionVectorScale;
    Dimensions2D renderSize;
    Dimensions2D upscaleSize;
    bool enableSharpening;
    float sharpness;
    float frameTimeDelta;
    float preExposure;
    bool reset;
    float cameraNear;
    float cameraFar;
    float cameraFovAngleVertical;
    float viewSpaceToMetersFactor;
    std::uint32_t flags;
};

// ffx_api.h: FFX_API_ENTRY ffxReturnCode_t ffxDispatch(ffxContext* context,
// const ffxDispatchDescHeader* desc).
using PfnDispatch = ReturnCode (*)(Context* context, const Header* desc);

}  // namespace leonida::ffx
