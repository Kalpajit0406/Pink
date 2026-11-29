// FSR 3 frame generation via the AMD FidelityFX SDK (runtime/src/fsr_fg.h):
// flag gating, the frameID +1 sequence, the camera-valid refusal, the
// PrepareV2 field mapping (no exposure anywhere), and the refusal to dispatch
// wait-for-presents while its type id is unverified. Game-free: a fake
// five-function API is injected; no DLL is loaded, no GPU is touched.
// This proves the integration scaffolding, NOT a working FG path — only a
// Dell run does that.

#include "../src/fsr_fg.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>

namespace {

using namespace leonida::fsr_fg;

std::atomic<int> failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAIL: %s\n", what);
    ++failures;
}

// A fake SDK: records every call and answers OK.
struct FakeApi {
    static int creates;
    static int destroys;
    static int configures;
    static int dispatches;
    static std::uint64_t last_configure_type;
    static std::uint64_t last_dispatch_type;
    static std::uint64_t last_frame_id;
    static bool last_prepare_had_camera;
    static void* context;

    static std::uint32_t create(void** ctx, ApiHeader* /*desc*/, const void* /*mem*/) {
        ++creates;
        context = reinterpret_cast<void*>(0x1234);
        *ctx = context;
        return 0;
    }
    static std::uint32_t destroy(void** ctx, const void* /*mem*/) {
        ++destroys;
        *ctx = nullptr;
        context = nullptr;
        return 0;
    }
    static std::uint32_t dispatch(void* /*ctx*/, ApiHeader* desc) {
        ++dispatches;
        last_dispatch_type = desc->type;
        if (desc->type == kDispatchPrepareV2Type) {
            const auto* prep = reinterpret_cast<const PrepareV2Desc*>(desc);
            last_frame_id = prep->frameID;
            last_prepare_had_camera = prep->cameraPosition[0] != 0 || prep->cameraPosition[1] != 0 ||
                                      prep->cameraPosition[2] != 0;
        }
        return 0;
    }
    static std::uint32_t query(void* /*ctx*/, ApiHeader* /*desc*/) { return 0; }
    static std::uint32_t configure(void* /*ctx*/, ApiHeader* desc) {
        ++configures;
        last_configure_type = desc->type;
        if (desc->type == kConfigureFramegenerationType) {
            const auto* cfg = reinterpret_cast<const ConfigureDesc*>(desc);
            last_frame_id = cfg->frameID;
        }
        return 0;
    }
};

int FakeApi::creates = 0;
int FakeApi::destroys = 0;
int FakeApi::configures = 0;
int FakeApi::dispatches = 0;
std::uint64_t FakeApi::last_configure_type = 0;
std::uint64_t FakeApi::last_dispatch_type = 0;
std::uint64_t FakeApi::last_frame_id = 0;
bool FakeApi::last_prepare_had_camera = false;
void* FakeApi::context = nullptr;

FrameInputs valid_inputs() {
    FrameInputs in;
    in.depth = reinterpret_cast<void*>(0x100);
    in.motion_vectors = reinterpret_cast<void*>(0x200);
    in.present_color = reinterpret_cast<void*>(0x300);
    in.hudless_color = reinterpret_cast<void*>(0x400);
    in.render_width = 1280;
    in.render_height = 720;
    in.display_width = 1280;
    in.display_height = 720;
    in.jitter_x = 0.25f;
    in.jitter_y = -0.25f;
    in.frame_time_delta_ms = 16.6f;
    in.camera_near = 0.1f;
    in.camera_far = 1000.0f;
    in.camera_fov_angle_vertical = 1.0f;
    in.camera_valid = true;
    in.camera_position[0] = 1;
    in.camera_position[1] = 2;
    in.camera_position[2] = 3;
    in.camera_up[0] = 0;
    in.camera_up[1] = 1;
    in.camera_up[2] = 0;
    in.camera_right[0] = 1;
    in.camera_right[1] = 0;
    in.camera_right[2] = 0;
    in.camera_forward[0] = 0;
    in.camera_forward[1] = 0;
    in.camera_forward[2] = -1;
    return in;
}

}  // namespace

int main() {
    // The corrected constants: the version is 4.0.2, the HUD-less linked
    // struct's type is 0x09, and there is no HUDLESS create flag anywhere
    // in this header (the brief's claimed name for one does not exist).
    check(kFramegenerationVersion == ((4u << 22) | (0u << 12) | 2u), "FG version is 4.0.2");
    check(kCreateFramegenerationHudlessType == 0x00020009u, "hudless linked struct type is 0x09");
    check(kDispatchPrepareV2Type == 0x0002000cu, "PrepareV2 type is 0x0002000c");
    check(kGeneratedFramesPerReal == 1, "2x only: one generated frame per real frame");
    check(!kWaitForPresentsTypeVerified, "wait-for-presents type id is unverified");

    // The flag is OFF by default (asked-for "1" only).
    if (!std::getenv("LEONIDA_FSR_FRAMEGEN"))
        check(!fsr_framegen_enabled(), "flag off by default when unset");

    // A fresh SDK is unloaded; frame() refuses before the context exists.
    FsrFgSdk sdk;
    check(sdk.state() == FsrFgSdk::State::Unloaded, "fresh SDK is unloaded");
    check(!sdk.frame(valid_inputs(), nullptr, nullptr, nullptr), "frame() refuses with no context");

    // Inject the fake API: loaded, context creation works.
    FsrFgSdk::Api api;
    api.create = &FakeApi::create;
    api.destroy = &FakeApi::destroy;
    api.dispatch = &FakeApi::dispatch;
    api.query = &FakeApi::query;
    api.configure = &FakeApi::configure;
    sdk.set_api(api);
    check(sdk.state() == FsrFgSdk::State::Loaded, "injected API loads");
    check(!sdk.context_ready(), "no context yet");
    VkDeviceContext device;
    device.vkDevice = reinterpret_cast<void*>(0x10);
    device.vkPhysicalDevice = reinterpret_cast<void*>(0x20);
    check(sdk.create_context(device, 1280, 720, 1280, 720, kEnableAsyncWorkloadSupport, /*back_buffer_format=*/1),
          "context creation succeeds");
    check(sdk.context_ready(), "context ready after creation");
    check(FakeApi::creates == 1, "create called once");

    // Camera vectors are REQUIRED: frame() refuses without them and dispatches nothing.
    FrameInputs no_camera = valid_inputs();
    no_camera.camera_valid = false;
    const int dispatches_before = FakeApi::dispatches;
    check(!sdk.frame(no_camera, nullptr, nullptr, nullptr), "frame() refuses without camera vectors");
    check(FakeApi::dispatches == dispatches_before, "no dispatch without camera vectors");

    // A missing depth / motion-vectors / present color also refuses.
    FrameInputs no_depth = valid_inputs();
    no_depth.depth = nullptr;
    check(!sdk.frame(no_depth, nullptr, nullptr, nullptr), "frame() refuses without depth");

    // A valid frame: configure, then PrepareV2, then Generate; frameID +1 exactly.
    check(sdk.frame(valid_inputs(), reinterpret_cast<void*>(0x500), reinterpret_cast<void*>(0x600),
                    reinterpret_cast<void*>(0x700)),
          "valid frame dispatches");
    check(FakeApi::configures == 1, "configure called once for the frame");
    check(FakeApi::dispatches == dispatches_before + 2, "PrepareV2 + Generate dispatched");
    check(FakeApi::last_dispatch_type == kDispatchFramegenerationType, "last dispatch is Generate");
    check(FakeApi::last_prepare_had_camera, "PrepareV2 carried the camera vectors");
    check(sdk.frame_id() == 1, "frameID is 1 after the first frame");
    check(sdk.frames_generated() == 1, "one generated frame counted");
    check(sdk.frame(valid_inputs(), reinterpret_cast<void*>(0x500), reinterpret_cast<void*>(0x600),
                    reinterpret_cast<void*>(0x700)),
          "second valid frame dispatches");
    check(sdk.frame_id() == 2, "frameID increments by exactly 1 each frame");
    check(FakeApi::last_frame_id == 2, "last dispatched frameID is 2");

    // Wait-for-presents refuses while its type id is unverified — a wrong
    // type id must never be dispatched to the driver.
    check(!sdk.wait_for_presents(reinterpret_cast<void*>(0x800)),
          "wait_for_presents refuses while unverified");
    check(FakeApi::dispatches == dispatches_before + 4, "no dispatch for the refused wait");

    // Shutdown disables FG via ffxConfigure, then destroys the context.
    sdk.shutdown();
    check(sdk.state() == FsrFgSdk::State::Unloaded, "shutdown unloads");
    check(FakeApi::destroys == 1, "destroy called once on shutdown");
    check(!sdk.frame(valid_inputs(), nullptr, nullptr, nullptr), "frame() refuses after shutdown");

    // An incomplete API (a missing function) is a failed load, not a crash.
    FsrFgSdk broken;
    FsrFgSdk::Api partial;
    partial.create = &FakeApi::create;
    broken.set_api(partial);
    check(broken.state() == FsrFgSdk::State::Failed, "partial API fails to load");

    if (failures) std::printf("%d failures\n", failures.load());
    return failures.load();
}
