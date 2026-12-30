#include "dx12_xess_fg_bridge.hpp"

#include <xell/xell_d3d12.h>
#include <xess_fg/xefg_swapchain_d3d12.h>

#include <cstdio>
#include <cstring>
#include <memory>

namespace {

struct Context {
    xell_context_handle_t latency{};
    xefg_swapchain_handle_t interpolation{};
    unsigned frame_id{1u};
    unsigned last_present_marked_frame{};
    bool running{};
    bool simulation_started{};

    ~Context() {
        if (interpolation) xefgSwapChainDestroy(interpolation);
        if (latency) xellDestroyContext(latency);
    }
};

void write_log(const char *message, xefg_swapchain_logging_level_t, void *) {
    std::fprintf(stderr, "[XeSS-FG] %s\n", message);
}

bool ok(xefg_swapchain_result_t result, const char *operation) {
    if (result >= XEFG_SWAPCHAIN_RESULT_SUCCESS) return true;
    std::fprintf(stderr, "[XeSS-FG] %s failed: %d\n", operation, static_cast<int>(result));
    return false;
}

bool tag(Context &context, ID3D12GraphicsCommandList *command, ID3D12Resource *resource,
         xefg_swapchain_resource_type_t type, D3D12_RESOURCE_STATES state, unsigned x,
         unsigned y, unsigned width, unsigned height) {
    xefg_swapchain_d3d12_resource_data_t data{};
    data.type = type;
    data.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
    data.pResource = resource;
    data.resourceBase = {x, y};
    data.resourceSize = {width, height};
    data.incomingState = state;
    return ok(xefgSwapChainD3D12TagFrameResource(context.interpolation, command, context.frame_id, &data),
              "tag resource");
}

} // namespace

extern "C" __declspec(dllexport) void *VcsXeFgOpen(ID3D12Device *device) {
    auto context = std::make_unique<Context>();
    if (xellD3D12CreateContext(device, &context->latency) != XELL_RESULT_SUCCESS) return nullptr;
    if (!ok(xefgSwapChainD3D12CreateContext(device, &context->interpolation), "create context")) return nullptr;
    xefgSwapChainSetLoggingCallback(context->interpolation, XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, write_log, nullptr);
    if (!ok(xefgSwapChainSetLatencyReduction(context->interpolation, context->latency), "attach XeLL")) return nullptr;
    return context.release();
}

extern "C" __declspec(dllexport) bool VcsXeFgCreateSwapchain(
    void *state, HWND window, const DXGI_SWAP_CHAIN_DESC1 *desc, ID3D12CommandQueue *queue,
    IDXGIFactory2 *factory, IDXGISwapChain3 **swapchain) {
    auto &context = *static_cast<Context *>(state);
    xell_sleep_params_t latency{};
    latency.bLowLatencyMode = 1u;
    if (xellSetSleepMode(context.latency, &latency) != XELL_RESULT_SUCCESS) return false;
    xefg_swapchain_d3d12_init_params_t init{};
    init.initFlags = XEFG_SWAPCHAIN_INIT_FLAG_INVERTED_DEPTH;
    init.maxInterpolatedFrames = 1u;
    init.uiMode = XEFG_SWAPCHAIN_UI_MODE_BACKBUFFER_HUDLESS;
    if (!ok(xefgSwapChainD3D12InitFromSwapChainDesc(context.interpolation, window, desc, nullptr,
            queue, factory, &init), "create swap chain")) return false;
    if (!ok(xefgSwapChainSetNumInterpolatedFrames(context.interpolation, 1u), "set interpolation count") ||
        !ok(xefgSwapChainSetUiCompositionState(context.interpolation,
            XEFG_SWAPCHAIN_UI_COMPOSITION_STATE_ENABLED), "enable HUD composition"))
        return false;
    return ok(xefgSwapChainD3D12GetSwapChainPtr(context.interpolation, IID_PPV_ARGS(swapchain)), "get swap chain");
}

extern "C" __declspec(dllexport) void VcsXeFgBegin(void *state) {
    auto &context = *static_cast<Context *>(state);
    if (!context.simulation_started)
        xellAddMarkerData(context.latency, context.frame_id, XELL_SIMULATION_START);
    xellAddMarkerData(context.latency, context.frame_id, XELL_SIMULATION_END);
    xellAddMarkerData(context.latency, context.frame_id, XELL_RENDERSUBMIT_START);
}

extern "C" __declspec(dllexport) bool VcsXeFgTag(
    void *state, ID3D12GraphicsCommandList *command, const vcs::Dx12XeFgFrame *frame) {
    auto &context = *static_cast<Context *>(state);
    constexpr auto shader_read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const auto depth_info = frame->depth->GetDesc();
    if (!tag(context, command, frame->depth, XEFG_SWAPCHAIN_RES_DEPTH, shader_read,
             0u, 0u, static_cast<unsigned>(depth_info.Width), depth_info.Height) ||
        !tag(context, command, frame->motion, XEFG_SWAPCHAIN_RES_MOTION_VECTOR, shader_read,
             0u, 0u, static_cast<unsigned>(depth_info.Width), depth_info.Height) ||
        !tag(context, command, frame->color, XEFG_SWAPCHAIN_RES_HUDLESS_COLOR, shader_read,
             frame->x, frame->y, frame->width, frame->height) ||
        !tag(context, command, frame->backbuffer, XEFG_SWAPCHAIN_RES_BACKBUFFER, D3D12_RESOURCE_STATE_PRESENT,
             frame->x, frame->y, frame->width, frame->height)) return false;

    xefg_swapchain_frame_constant_data_t constants{};
    std::memcpy(constants.viewMatrix, frame->view, sizeof(constants.viewMatrix));
    std::memcpy(constants.projectionMatrix, frame->projection, sizeof(constants.projectionMatrix));
    constants.jitterOffsetX = frame->jitter_x;
    constants.jitterOffsetY = frame->jitter_y;
    constants.motionVectorScaleX = constants.motionVectorScaleY = 1.0f;
    constants.frameRenderTime = frame->render_time_ms;
    constants.resetHistory = frame->reset || !context.running;
    return ok(xefgSwapChainTagFrameConstants(context.interpolation, context.frame_id, &constants),
              "tag frame constants");
}

extern "C" __declspec(dllexport) bool VcsXeFgBeforePresent(void *state, bool valid) {
    auto &context = *static_cast<Context *>(state);
    if (context.running != valid) {
        if (!ok(xefgSwapChainSetEnabled(context.interpolation, valid), "toggle frame generation"))
            return false;
        context.running = valid;
    }
    if (context.last_present_marked_frame != context.frame_id) {
        xellAddMarkerData(context.latency, context.frame_id, XELL_RENDERSUBMIT_END);
        xellAddMarkerData(context.latency, context.frame_id, XELL_PRESENT_START);
        context.last_present_marked_frame = context.frame_id;
    }
    return !valid || ok(xefgSwapChainSetPresentId(context.interpolation, context.frame_id), "set present ID");
}

extern "C" __declspec(dllexport) vcs::Dx12XeFgPresentStatus VcsXeFgAfterPresent(void *state) {
    auto &context = *static_cast<Context *>(state);
    xellAddMarkerData(context.latency, context.frame_id, XELL_PRESENT_END);
    xefg_swapchain_present_status_t status{};
    const auto result = xefgSwapChainGetLastPresentStatus(context.interpolation, &status);
    ++context.frame_id;
    xellSleep(context.latency, context.frame_id);
    xellAddMarkerData(context.latency, context.frame_id, XELL_SIMULATION_START);
    context.simulation_started = true;
    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS) return {};
    return {status.framesPresented, static_cast<int>(status.frameGenResult), status.isFrameGenEnabled != 0u};
}

extern "C" __declspec(dllexport) void VcsXeFgClose(void *state) {
    delete static_cast<Context *>(state);
}
