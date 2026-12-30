#include "ge_gpu_backend.hpp"
#include "frame_cadence.hpp"
#include "dx12_ge_model_shader.hpp"
#include "ge_cloud_camera_math.hpp"
#include "ge_cloudworks_present_shader.hpp"
#include "ge_temporal_math.hpp"
#include "dx12_temporal_shader.hpp"
#include "dx12_dlss_bridge.hpp"
#include "dx12_frame_generation.hpp"
#include "dx12_texture_reserve.hpp"
#include "psprecomp/guest_memory.hpp"
#include "vcs_config.hpp"
#include "texture_replacements.hpp"
#include "vcs_runtime_log.hpp"
#define XXH_INLINE_ALL
#include "../third_party/xxhash/xxhash.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <memory>
#include <iterator>
#include <span>
#include <sstream>
#include <utility>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
#include "dx12_fsr.hpp"
#include "dx12_fsr_shader.hpp"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include "dx12_xess_fg_bridge.hpp"
#endif

namespace vcs {

#if defined(_WIN32)
namespace {

using Microsoft::WRL::ComPtr;
constexpr std::uint32_t kReferenceWidth = 480u;
constexpr std::uint32_t kReferenceHeight = 272u;
constexpr std::size_t kGeometryUploadCapacity = 64u * 1024u * 1024u;
constexpr std::size_t align_geometry_upload(std::size_t bytes, std::size_t alignment) noexcept {
    return (bytes + alignment - 1u) & ~(alignment - 1u);
}

constexpr std::size_t kRawModelConstantStride = align_geometry_upload(
    sizeof(GeGpuModelState), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

struct GeometryUploadLayout {
    std::size_t packed_offset;
    std::size_t raw_offset;
    std::size_t index_offset;
    std::size_t model_constants_offset;
    std::size_t total_bytes;
};

constexpr GeometryUploadLayout geometry_upload_layout(std::size_t vertex_bytes,
    std::size_t packed_bytes, std::size_t raw_bytes, std::size_t index_bytes,
    std::size_t raw_draw_count) noexcept {
    const auto packed_offset = align_geometry_upload(vertex_bytes, 4u);
    const auto raw_offset = align_geometry_upload(packed_offset + packed_bytes,
        raw_bytes == 0u ? 4u : D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);
    const auto index_offset = align_geometry_upload(raw_offset + raw_bytes, 4u);
    const auto index_end = index_offset + index_bytes;
    const auto model_constants_offset = raw_draw_count == 0u ? index_end :
        align_geometry_upload(index_end, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    return {packed_offset, raw_offset, index_offset, model_constants_offset,
            model_constants_offset + raw_draw_count * kRawModelConstantStride};
}
// Stage 45.2: persistent per-frame texture upload arena. The 44.7 path created,
// mapped and destroyed one committed upload resource for every decoded texture.
// Streaming bursts therefore paid kernel/D3D12 allocation overhead on the hot GE
// thread even though the bytes live only until the frame fence completes. Keep a
// mapped arena per frame slot instead; fence-slot reuse makes it safe without any
// extra synchronization. Oversized bursts retain a committed-resource fallback.
constexpr std::size_t kHdUploadPerFrame = 8u * 1024u * 1024u;
constexpr std::size_t kTextureUploadCapacity = 2u * kHdUploadPerFrame;
constexpr UINT64 kTextureHeapPageSize = 4ull * 1024u * 1024u;
constexpr std::size_t kMaxTextureHeapPages = 192u;
constexpr std::size_t kHdImagesPerFrame = 6u;
constexpr auto kHdPromotionWindow = std::chrono::milliseconds(2);
constexpr std::uint64_t kHdVramHeadroom = 64ull * 1024u * 1024u;
constexpr DXGI_FORMAT kColorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT;
constexpr DXGI_FORMAT kCloudFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr UINT kFrameCount = 2u;
constexpr UINT kSrvCapacity = 65536u;
constexpr UINT kRawModelDescriptorsPerFrame = 4096u * 2u;
constexpr UINT kSrvHeapCapacity = kSrvCapacity + kFrameCount * kRawModelDescriptorsPerFrame;
constexpr UINT kSamplerCapacity = 128u;
constexpr UINT kFramebufferTargetCapacity = 256u;
constexpr std::uint32_t kVcsWorldFramebuffer = 0x00088000u;
constexpr std::uint32_t kVcsComposedFramebuffer = 0x00178000u;

bool raw_model_requested() noexcept {
    const char *value = std::getenv("PSPRECOMP_GE_GPU_RAW_MODEL");
    return value != nullptr ? std::strcmp(value, "1") == 0
                            : vcs_configuration().rendering.performance_tuning;
}

struct Dx12Batch {
    GeGpuDrawDescriptor draw{};
    std::uint32_t first_vertex{};
    std::uint32_t vertex_count{};
    std::uint32_t first_index{};
    std::uint32_t index_count{};
    bool indexed{};
    // Dominant VCS 0x000115 stream kept in its original 10-byte PSP encoding.
    // A separate IA layout/VS decodes UV/5551/s16 directly on the GPU.
    bool packed_0115{};
    // Raw model records are kept in the same fence-scoped frame upload arena as
    // the ordinary and packed vertex streams. The shader-facing model state is
    // copied by value at submission time, so no guest pointer survives the draw.
    bool raw_model{};
    std::uint32_t first_raw_byte{};
    std::uint32_t raw_stride{};
    std::uint32_t raw_descriptor_index{};
    std::uint32_t raw_model_slot{};
    std::uint32_t logical_draw_count{1u};
    bool framebuffer_feedback{};
    std::uint32_t feedback_address{};
    // Stage 44.7: keep model-space vertices model-space. The 44.6 backend
    // multiplied every hardware-transform vertex on the CPU before upload,
    // throwing away the main reason for having a native GPU frontend.
    bool hardware_transform{};
    GeGpuHardwareTransform transform{};
};

struct Dx12TransformConstants {
    std::array<float, 4> row0{};
    std::array<float, 4> row1{};
    std::array<float, 4> row2{};
    std::array<float, 4> row3{};
    std::array<float, 4> view_z{};
    std::array<float, 4> uv{1.0f, 1.0f, 0.0f, 0.0f};
    std::array<float, 4> fog{};
    std::array<std::uint32_t, 4> control{};
    // Stage 45.5: affine per-draw vertex lighting for the packed 0x0115 path.
    // This replaces tens of thousands of CPU lighting evaluations with eight
    // root constants and one VS MAD.
    std::array<float, 4> color_mul{1.0f, 1.0f, 1.0f, 1.0f};
    std::array<float, 4> color_add{};
};
static_assert(sizeof(Dx12TransformConstants) == 40u * sizeof(std::uint32_t));

// Stage 45.4: the native DX12 upload stream now carries only attributes that
// actually vary per vertex.  Alpha/texture/fog/framebuffer state is constant
// for a PSP draw and is sent once as root constants.  The old stream was 56
// bytes/vertex; this one is 36 bytes (-35.7% CPU memcpy + upload traffic).
struct Dx12UploadVertex {
    float x{};
    float y{};
    float z{};
    float w{1.0f};
    std::uint32_t rgba{0xFFFFFFFFu};
    float u{};
    float v{};
    float fog_factor{1.0f};
    float q{1.0f};
};
static_assert(sizeof(Dx12UploadVertex) == 36u);

struct Dx12PixelConstants {
    std::uint32_t alpha_control{};
    std::uint32_t texture_control{};
    std::uint32_t texture_env{};
    std::uint32_t fog_control{};
    std::uint32_t framebuffer_format{};
};
static_assert(sizeof(Dx12PixelConstants) == 5u * sizeof(std::uint32_t));

struct CloudCameraCandidate {
    std::array<float, 12> view{};
    std::array<float, 16> projection{};
    // scale X/Y, center X/Y and offset X/Y from the GE viewport. Keeping this
    // with the exact draw camera lets the present shader reconstruct the same
    // rays that the native geometry path rasterized.
    std::array<float, 6> viewport{};
    std::array<float, 3> camera_position{};
    std::uint32_t target{};
    std::uint64_t weight{};
    std::uint64_t occluding_weight{};
    std::array<float, 2> depth_viewport{};
};

struct CloudShaderConstants {
    std::array<float, 4> ray_right_time{};
    std::array<float, 4> ray_up_seed{};
    std::array<float, 4> ray_forward_opacity{};
    std::array<float, 4> camera_settings{};
    std::array<float, 4> coverage_speed{};
    std::array<float, 4> sun_direction_day{};
    std::array<float, 4> sun_color_atmosphere{};
    std::array<float, 4> cloud_color_mist{};
    std::array<float, 4> fog_color_start{};
    std::array<float, 4> brightness_padding{};
};
static_assert(sizeof(CloudShaderConstants) == 40u * sizeof(std::uint32_t));

struct CloudTemporalConstants {
    std::array<float, 4> previous_right_history{};
    std::array<float, 4> previous_up_blend{};
    std::array<float, 4> previous_forward_spatial{};
    std::array<float, 4> texel_subpixel{};
    std::array<float, 4> control{};
};
static_assert(sizeof(CloudTemporalConstants) == 20u * sizeof(std::uint32_t));

struct Dx12TextureHeapPage {
    ComPtr<ID3D12Heap> heap;
    UINT64 cursor{};
};

struct Dx12TransientResource {
    std::shared_ptr<Dx12TextureHeapPage> heap_page;
    ComPtr<ID3D12Resource> resource;
};

struct Dx12FrameResources {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12Resource> upload_buffer;
    std::byte *mapped_upload{};
    ComPtr<ID3D12Resource> texture_upload_buffer;
    std::byte *mapped_texture_upload{};
    std::size_t texture_upload_cursor{};
    UINT64 fence_value{};
    ComPtr<ID3D12QueryHeap> gpu_timestamp_queries;
    ComPtr<ID3D12Resource> gpu_timestamp_readback;
    std::uint64_t gpu_timestamp_vblank{};
    bool gpu_timestamp_pending{};
    std::vector<Dx12TransientResource> transient_resources;
    UINT raw_model_descriptor_cursor{};
};

struct Dx12Texture {
    GeGpuDrawDescriptor descriptor{};
    std::shared_ptr<Dx12TextureHeapPage> heap_page;
    ComPtr<ID3D12Resource> image;
    ComPtr<ID3D12Resource> pending_upload;
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t mip_levels{1u};
    std::uint32_t srv_index{};
    std::uint32_t sampler_index{};
    std::uint64_t checksum{};
    std::uint64_t signature_epoch{};
    std::uint64_t last_used_epoch{};
    std::uint64_t replacement_retry_epoch{};
    std::uint64_t pending_replacement{};
    std::size_t byte_size{};
    std::vector<std::byte> rgba8;
    TextureReplacement replacement;
    std::span<const std::byte> pixels() const noexcept {
        return replacement ? replacement.pixels : std::span<const std::byte>(rgba8);
    }
    bool upload_recorded{};
};

struct Dx12FramebufferTarget {
    std::uint32_t address{};
    std::uint32_t width{};
    std::uint32_t height{};
    // Logical PSP coordinate/texture extent represented by this target. The
    // Stage 44.6 backend treated every target as 480x272 even though VCS uses
    // larger offscreen surfaces (the world surface is sampled back through a
    // larger texture). That cropped the offscreen image before composition and
    // appeared as a large zoom in the first physical DX12 run.
    std::uint32_t logical_width{};
    std::uint32_t logical_height{};
    // `color` is always a single-sample shader-readable image. With MSAA=1 it
    // is also the render target. With MSAA>1, `msaa_color` receives rasterized
    // samples and is resolved into `color` before feedback/presentation.
    ComPtr<ID3D12Resource> color;
    ComPtr<ID3D12Resource> msaa_color;
    ComPtr<ID3D12Resource> depth;
    ComPtr<ID3D12Resource> feedback_copy;
    std::uint32_t rtv_index{};
    std::uint32_t dsv_index{};
    std::uint32_t srv_index{};
    std::uint32_t feedback_srv_index{};
    std::uint32_t depth_srv_index{};
    D3D12_RESOURCE_STATES color_state{D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
    D3D12_RESOURCE_STATES msaa_state{D3D12_RESOURCE_STATE_RENDER_TARGET};
    D3D12_RESOURCE_STATES feedback_state{D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
    std::uint64_t last_render_epoch{};
};

struct Dx12RetiredSrv {
    std::uint32_t index{};
    UINT64 fence_value{};
};

struct CloudRenderTarget {
    ComPtr<ID3D12Resource> image;
    std::uint32_t rtv_index{};
    std::uint32_t srv_index{};
    std::uint32_t width{};
    std::uint32_t height{};
    D3D12_RESOURCE_STATES state{D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
};

struct Dx12TemporalInputs {
    bool enabled{};
    bool diagnostic{};
    DlssQuality dlss_quality{DlssQuality::Off};
    Fsr1Quality fsr_quality{Fsr1Quality::Off};
    Dx12Fsr fsr;
    std::chrono::steady_clock::time_point last_evaluation{};
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12RootSignature> resolve_root;
    ComPtr<ID3D12PipelineState> resolve_pipeline;
    Dx12FramebufferTarget composed_world;
    CloudRenderTarget motion;
    CloudRenderTarget depth;
    GeTemporalMatrix previous_world_to_clip{};
    std::array<float, 3> previous_position{};
    std::array<float, 3> previous_forward{};
    std::uint64_t epoch{};
    std::uint32_t logical_width{};
    std::uint32_t logical_height{};
    ComPtr<ID3D12Resource> probe;
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 2> footprint{};
    UINT64 probe_bytes{};
    std::uint64_t scene_frames{};
    bool probe_reset{};
    HMODULE dlss_module{};
    Dx12DlssInitialize dlss_initialize{};
    void *dlss_context{};
    Dx12DlssEvaluate dlss_evaluate{};
    Dx12DlssReleaseFeature dlss_release_feature{};
    Dx12DlssShutdown dlss_shutdown{};
    Dx12DlssShutdown dlss_close_process{};
    ComPtr<ID3D12Resource> upscale_output;
    std::uint32_t upscale_output_srv{};
    ComPtr<ID3D12Resource> upscale_probe;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT upscale_footprint{};
    UINT64 upscale_probe_bytes{};
    std::uint32_t upscale_output_width{};
    std::uint32_t upscale_output_height{};
    std::uint64_t upscale_frames{};
    std::uint64_t upscale_composed_frames{};

    bool reconstructing() const {
        return dlss_quality != DlssQuality::Off || fsr_quality != Fsr1Quality::Off;
    }

    const char *upscaler_name() const {
        return fsr_quality != Fsr1Quality::Off ? "FSR temporal" : "DLSS";
    }
};

struct Dx12XeFg {
    HMODULE module{};
    void *context{};
    Dx12XeFgOpen open{};
    Dx12XeFgCreateSwapchain create_swapchain{};
    Dx12XeFgBegin begin{};
    Dx12XeFgTag tag{};
    Dx12XeFgBeforePresent before_present{};
    Dx12XeFgAfterPresent after_present{};
    Dx12XeFgClose close{};
    bool available{};
    bool requested{};
    bool proxy_active{};
    bool composite_ready{};
    std::uint64_t world_epoch{};
    std::uint64_t last_tagged_world{};
    std::uint64_t input_world{};
    bool reset_world{};
    bool reset_inputs{};
    bool scene_upscaled{};
    CloudCameraCandidate camera{};
    std::array<float, 2> world_jitter{};
    std::array<float, 2> input_jitter{};
    GeTemporalMatrix input_view{};
    GeTemporalMatrix input_projection{};
    ComPtr<ID3D12PipelineState> inputs_pipeline;
    ComPtr<ID3D12PipelineState> color_pipeline;
    CloudRenderTarget scene_color;
    CloudRenderTarget motion;
    CloudRenderTarget depth;
    CloudRenderTarget color;
    PresentationRectangle region{};
    std::chrono::steady_clock::time_point last_present{};
};

struct Dx12DlssFg {
    bool supported{};
    bool requested{};
    bool logged_unavailable{};
    Dx12DlssFgSupported query_supported{};
    Dx12DlssFgInitialize initialize{};
    Dx12DlssFgEvaluate evaluate{};
    Dx12DlssFgShutdown shutdown{};
    Dx12DlssFgShutdown close_process{};
    void *context{};
    ComPtr<ID3D12Resource> real_backbuffer;
    std::uint32_t real_rtv_index{};
    UINT real_width{};
    UINT real_height{};
    ComPtr<ID3D12Resource> interp_backbuffer;
    UINT interp_width{};
    UINT interp_height{};
    ComPtr<ID3D12Resource> disable_flag;
    UINT64 copy_fence_value{};
    std::uint64_t frame_id{1u};
    std::uint64_t last_tagged_world{};
};

struct Dx12GeState {
    GeGpuBackendReport report{};
    bool enabled{};
    std::uint32_t display_framebuffer{};
    std::uint32_t target_width{480u};
    std::uint32_t target_height{272u};
    std::uint32_t composition_width{480u};
    std::uint32_t composition_height{272u};
    std::uint32_t world_canvas_width{480u};
    std::uint32_t world_canvas_height{272u};
    std::uint32_t composed_canvas_width{480u};
    std::uint32_t composed_canvas_height{272u};
    UINT sample_count{1u};
    UINT sample_quality{};
    DXGI_FORMAT depth_format{kDepthFormat};
    std::uint32_t depth_bits{32u};
    std::vector<Dx12UploadVertex> vertices;
    std::vector<std::byte> packed_0115_vertices;
    std::vector<std::byte> raw_model_vertices;
    std::vector<GeGpuModelState> raw_model_states;
    std::size_t raw_model_draw_count{};
    std::vector<std::uint32_t> indices;
    std::vector<Dx12Batch> batches;
    std::vector<CloudCameraCandidate> cloud_cameras;
    std::vector<std::byte> frame_rgba;
    std::vector<std::byte> last_texture_rgba;

    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    std::array<Dx12FrameResources, kFrameCount> frames;
    UINT frame_cursor{};
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12CommandAllocator> texture_allocator;
    ComPtr<ID3D12GraphicsCommandList> texture_list;
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    ComPtr<ID3D12DescriptorHeap> dsv_heap;
    ComPtr<ID3D12DescriptorHeap> srv_heap;
    ComPtr<ID3D12DescriptorHeap> sampler_heap;
    UINT rtv_stride{};
    UINT dsv_stride{};
    UINT srv_stride{};
    UINT sampler_stride{};
    UINT next_rtv{};
    UINT next_dsv{};
    UINT next_srv{1u};
    UINT next_sampler{1u};
    std::unordered_map<std::uint32_t, Dx12FramebufferTarget> frame_targets;
    ComPtr<ID3D12Resource> readback_buffer;
    ComPtr<ID3D12Resource> published_readback_buffer;
    std::span<const std::byte> published_readback_rgba;
    UINT64 published_readback_capacity{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT readback_footprint{};
    UINT64 readback_bytes{};
    UINT64 readback_capacity{};
    UINT64 pending_readback_fence{};
    std::uint64_t pending_readback_vblank{};
    std::uint32_t pending_readback_target{};
    std::uint64_t busy_readback_intervals{};
    ComPtr<ID3D12Fence> fence;
    HANDLE fence_event{};
    UINT64 next_fence{1u};
    UINT64 gpu_timestamp_frequency{};
    ComPtr<ID3D12RootSignature> root_signature;
    ComPtr<ID3D12RootSignature> cloud_root_signature;
    ComPtr<ID3DBlob> vertex_shader;
    ComPtr<ID3DBlob> packed_0115_vertex_shader;
    ComPtr<ID3DBlob> raw_model_vertex_shader;
    ComPtr<ID3DBlob> pixel_shader;
    std::unordered_map<std::uint64_t, ComPtr<ID3D12PipelineState>> pipelines;
    std::unordered_map<std::uint64_t, Dx12Texture> textures;
    // A changing PSP palette can resolve to the same immutable HD file.
    std::unordered_map<std::uint64_t, std::uint64_t> replacement_keys;
    // Hot draw streams reuse the same texture for long runs. Avoid repeating an
    // unordered_map probe in texture_available() and again while recording the
    // same batch sequence. unordered_map node addresses survive rehash; the
    // cache is explicitly cleared before erasing any texture node.
    std::uint64_t last_texture_lookup_key{};
    Dx12Texture *last_texture_lookup{};
    std::vector<std::uint64_t> pending_texture_keys;
    std::vector<std::shared_ptr<Dx12TextureHeapPage>> texture_heap_pages;
    std::array<std::vector<Dx12TransientResource>, dx12_reserve_shapes.size()> texture_reserve;
    std::uint32_t texture_reserve_hits{};
    std::uint64_t placed_texture_creates{};
    std::uint64_t texture_heap_resets{};
    bool texture_heap_pool_enabled{};
    std::size_t texture_heap_page_limit{kMaxTextureHeapPages};
    bool texture_heap_reuse_blocked{};
    bool raw_model_enabled{};
    std::vector<std::uint32_t> free_texture_srvs;
    std::vector<Dx12RetiredSrv> retired_texture_srvs;
    std::unordered_map<std::uint64_t, std::uint32_t> sampler_cache;
    std::unordered_set<std::uint32_t> known_frame_targets;
    std::uint32_t last_registered_framebuffer_target{0xFFFFFFFFu};
    std::uint64_t texture_cache_bytes{};
    std::uint64_t hd_upload_bytes{};
    std::uint32_t hd_upload_count{};
    std::chrono::steady_clock::time_point hd_first_promotion{};
    std::uint64_t hd_vram_remaining{UINT64_MAX};
    std::uint64_t hd_next_budget_query{};
    std::uint64_t frame_epoch{1u};

    ComPtr<IDXGISwapChain3> swapchain;
    ComPtr<ID3D12DescriptorHeap> swap_rtv_heap;
    std::array<ComPtr<ID3D12Resource>, kFrameCount> backbuffers;
    UINT swap_rtv_stride{};
    std::uint32_t swap_width{};
    std::uint32_t swap_height{};
    ComPtr<ID3D12PipelineState> present_pipeline;
    ComPtr<ID3D12PipelineState> fsr_easu_pipeline;
    ComPtr<ID3D12PipelineState> fsr_rcas_pipeline;
    CloudRenderTarget fsr_easu_target;
    Dx12TemporalInputs temporal;
    Dx12XeFg xefg;
    Dx12DlssFg dlss_fg;
    bool fsr_target_failed{};
    ComPtr<ID3D12PipelineState> cloud_target_pipeline;
    ComPtr<ID3D12PipelineState> cloud_resolve_pipeline;
    ComPtr<ID3D12PipelineState> cloud_composite_pipeline;
    ComPtr<ID3DBlob> present_vertex_shader;
    ComPtr<ID3DBlob> present_pixel_shader;
    ComPtr<ID3DBlob> cloud_target_pixel_shader;
    ComPtr<ID3DBlob> cloud_resolve_pixel_shader;
    ComPtr<ID3DBlob> cloud_composite_pixel_shader;
    std::array<CloudRenderTarget, 2> cloud_history;
    CloudRenderTarget cloud_march;
    std::array<std::uint32_t, 2> cloud_resolve_srv_base{};
    std::uint32_t cloud_history_index{};
    std::uint32_t cloud_temporal_frame{};
    std::array<float, 3> cloud_previous_camera{};
    std::array<float, 9> cloud_previous_ray_basis{};
    bool cloud_history_valid{};
    bool direct_present_ok{};
    std::uint32_t presented_framebuffer{};
    std::uint32_t missed_display_intervals{};
    bool swapchain_tearing{};
    bool nonblocking_present{};
    HWND native_window{};
    bool readback_enabled{};
    bool asynchronous_window_copy{};
    bool use_window_copy{};
    bool menu_readback{};
    bool texture_upload_ring_enabled{true};
    bool async_hd_textures{};
    std::string adapter_name;
};

Dx12GeState &state() {
    static Dx12GeState s;
    return s;
}

bool query_local_video_memory(const Dx12GeState &s, DXGI_QUERY_VIDEO_MEMORY_INFO &memory) noexcept {
    ComPtr<IDXGIAdapter3> adapter;
    return s.adapter && SUCCEEDED(s.adapter.As(&adapter)) &&
        SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory));
}

std::uint64_t hash_mix(std::uint64_t hash, std::uint64_t value) noexcept {
    hash ^= value + 0x9E3779B97F4A7C15ull + (hash << 6u) + (hash >> 2u);
    return hash;
}

struct Dx12PerfScope {
    using Clock = std::chrono::steady_clock;
    std::uint64_t &calls;
    std::uint64_t &nanoseconds;
    Clock::time_point start;

    Dx12PerfScope(std::uint64_t &count, std::uint64_t &total)
        : calls(count), nanoseconds(total), start(timing_enabled() ? Clock::now() : Clock::time_point{}) {}

    ~Dx12PerfScope() {
        if (!timing_enabled()) return;
        ++calls;
        nanoseconds += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
    }

    static bool timing_enabled() noexcept {
        static const bool active = [] {
            const char *value = std::getenv("PSPRECOMP_GPU_TIMING_DIAG");
            return value && *value && std::strcmp(value, "0") != 0;
        }();
        return active;
    }
};

constexpr UINT kGpuTimestampCount = 2u;
constexpr SIZE_T kGpuTimestampBytes = kGpuTimestampCount * sizeof(UINT64);

bool initialize_gpu_execution_timing(Dx12GeState &s, D3D12_RESOURCE_DESC buffer) noexcept {
    UINT64 frequency = 0u;
    if (FAILED(s.queue->GetTimestampFrequency(&frequency)) || frequency == 0u) return false;

    D3D12_QUERY_HEAP_DESC queries{};
    queries.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    queries.Count = kGpuTimestampCount;
    D3D12_HEAP_PROPERTIES readback_heap{};
    readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
    buffer.Width = kGpuTimestampBytes;
    for (Dx12FrameResources &frame : s.frames) {
        if (FAILED(s.device->CreateQueryHeap(&queries, IID_PPV_ARGS(&frame.gpu_timestamp_queries))) ||
            FAILED(s.device->CreateCommittedResource(&readback_heap, D3D12_HEAP_FLAG_NONE, &buffer,
                       D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&frame.gpu_timestamp_readback)))) {
            for (Dx12FrameResources &incomplete : s.frames) {
                incomplete.gpu_timestamp_queries.Reset();
                incomplete.gpu_timestamp_readback.Reset();
            }
            return false;
        }
    }
    s.gpu_timestamp_frequency = frequency;
    return true;
}

void log_completed_gpu_execution(Dx12GeState &s, Dx12FrameResources &frame) noexcept {
    if (!frame.gpu_timestamp_pending) return;
    const UINT64 completed = s.fence->GetCompletedValue();
    if (completed < frame.fence_value) return;
    frame.gpu_timestamp_pending = false;
    if (completed == UINT64_MAX) return; // Device removal does not complete the query.

    const D3D12_RANGE read_range{0u, kGpuTimestampBytes};
    void *mapped = nullptr;
    if (FAILED(frame.gpu_timestamp_readback->Map(0u, &read_range, &mapped))) return;
    std::array<UINT64, kGpuTimestampCount> timestamps{};
    if (mapped != nullptr) std::memcpy(timestamps.data(), mapped, kGpuTimestampBytes);
    const D3D12_RANGE no_write{0u, 0u};
    frame.gpu_timestamp_readback->Unmap(0u, &no_write);
    if (timestamps[1] <= timestamps[0]) return;

    const double duration_us = static_cast<double>(timestamps[1] - timestamps[0]) * 1'000'000.0 /
                               static_cast<double>(s.gpu_timestamp_frequency);
    write_frame_diagnostic("[gpu-execution] vblank=%llu duration_us=%.0f\n",
                           static_cast<unsigned long long>(frame.gpu_timestamp_vblank), duration_us);
}

std::uint64_t texture_key(const GeGpuDrawDescriptor &draw) noexcept {
    if (draw.texture_cache_key_hint != 0u) return draw.texture_cache_key_hint;
    std::uint64_t key = 0xCBF29CE484222325ull;
    const std::uint32_t levels = draw.texture_level_addresses[0] != 0u && draw.texture_mipmap_enabled
        ? std::min<std::uint32_t>(8u, draw.texture_max_level + 1u) : 1u;
    key = hash_mix(key, levels);
    for (std::uint32_t level = 0u; level < levels; ++level) {
        key = hash_mix(key, draw.texture_level_addresses[level] != 0u
            ? draw.texture_level_addresses[level] : draw.texture_address);
        key = hash_mix(key, draw.texture_level_buffer_widths[level] != 0u
            ? draw.texture_level_buffer_widths[level] : draw.texture_buffer_width);
        key = hash_mix(key, draw.texture_level_widths[level] != 0u
            ? draw.texture_level_widths[level] : draw.texture_width);
        key = hash_mix(key, draw.texture_level_heights[level] != 0u
            ? draw.texture_level_heights[level] : draw.texture_height);
    }
    key = hash_mix(key, draw.texture_format);
    key = hash_mix(key, draw.clut_address);
    key = hash_mix(key, draw.clut_format);
    key = hash_mix(key, draw.clut_shift);
    key = hash_mix(key, draw.clut_mask);
    key = hash_mix(key, draw.clut_start);
    key = hash_mix(key, draw.clut_checksum);
    key = hash_mix(key, static_cast<std::uint64_t>(draw.texture_swizzled));
    key = hash_mix(key, static_cast<std::uint64_t>(draw.texture_min_linear));
    key = hash_mix(key, static_cast<std::uint64_t>(draw.texture_mag_linear));
    key = hash_mix(key, static_cast<std::uint64_t>(draw.texture_mipmap_enabled));
    key = hash_mix(key, static_cast<std::uint64_t>(draw.texture_mipmap_linear));
    key = hash_mix(key, draw.texture_max_level);
    key = hash_mix(key, draw.texture_level_mode);
    key = hash_mix(key, static_cast<std::uint32_t>(draw.texture_level_offset16));
    key = hash_mix(key, draw.texture_selected_level);
    key = hash_mix(key, static_cast<std::uint64_t>(draw.texture_clamp_u));
    key = hash_mix(key, static_cast<std::uint64_t>(draw.texture_clamp_v));
    return key;
}

D3D12_CPU_DESCRIPTOR_HANDLE rtv_cpu(Dx12GeState &s, UINT index) noexcept {
    D3D12_CPU_DESCRIPTOR_HANDLE h = s.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(index) * s.rtv_stride;
    return h;
}

D3D12_CPU_DESCRIPTOR_HANDLE dsv_cpu(Dx12GeState &s, UINT index) noexcept {
    D3D12_CPU_DESCRIPTOR_HANDLE h = s.dsv_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(index) * s.dsv_stride;
    return h;
}

D3D12_CPU_DESCRIPTOR_HANDLE srv_cpu(Dx12GeState &s, UINT index) noexcept {
    D3D12_CPU_DESCRIPTOR_HANDLE h = s.srv_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(index) * s.srv_stride;
    return h;
}

D3D12_GPU_DESCRIPTOR_HANDLE srv_gpu(Dx12GeState &s, UINT index) noexcept {
    D3D12_GPU_DESCRIPTOR_HANDLE h = s.srv_heap->GetGPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<UINT64>(index) * s.srv_stride;
    return h;
}

D3D12_CPU_DESCRIPTOR_HANDLE sampler_cpu(Dx12GeState &s, UINT index) noexcept {
    D3D12_CPU_DESCRIPTOR_HANDLE h = s.sampler_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(index) * s.sampler_stride;
    return h;
}

D3D12_GPU_DESCRIPTOR_HANDLE sampler_gpu(Dx12GeState &s, UINT index) noexcept {
    D3D12_GPU_DESCRIPTOR_HANDLE h = s.sampler_heap->GetGPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<UINT64>(index) * s.sampler_stride;
    return h;
}

void reap_retired_texture_srvs(Dx12GeState &s) noexcept {
    if (!s.fence || s.retired_texture_srvs.empty()) return;
    const UINT64 completed = s.fence->GetCompletedValue();
    if (completed == UINT64_MAX) return;
    std::size_t write = 0u;
    for (std::size_t i = 0u; i < s.retired_texture_srvs.size(); ++i) {
        const Dx12RetiredSrv retired = s.retired_texture_srvs[i];
        if (retired.fence_value == 0u || completed >= retired.fence_value) {
            s.free_texture_srvs.push_back(retired.index);
        } else {
            if (write != i) s.retired_texture_srvs[write] = retired;
            ++write;
        }
    }
    s.retired_texture_srvs.resize(write);
}

std::uint32_t allocate_texture_srv(Dx12GeState &s) noexcept {
    reap_retired_texture_srvs(s);
    if (!s.free_texture_srvs.empty()) {
        const std::uint32_t index = s.free_texture_srvs.back();
        s.free_texture_srvs.pop_back();
        ++s.report.recycled_texture_descriptor_sets;
        return index;
    }
    if (s.next_srv >= kSrvCapacity) return 0u;
    return s.next_srv++;
}

void retire_texture_srv(Dx12GeState &s, std::uint32_t index) noexcept {
    if (index == 0u) return;
    UINT64 retire_after = 0u;
    for (const Dx12FrameResources &frame : s.frames)
        retire_after = std::max(retire_after, frame.fence_value);
    const UINT64 completed = s.fence ? s.fence->GetCompletedValue() : 0u;
    if (!s.fence || retire_after == 0u || (completed != UINT64_MAX && completed >= retire_after))
        s.free_texture_srvs.push_back(index);
    else
        s.retired_texture_srvs.push_back({index, retire_after});
}

std::uint32_t allocate_target_srv(Dx12GeState &s) noexcept {
    return allocate_texture_srv(s);
}

void recycle_target_srv_idle(Dx12GeState &s, std::uint32_t &index) noexcept {
    if (index == 0u) return;
    s.free_texture_srvs.push_back(index);
    index = 0u;
}

D3D12_CPU_DESCRIPTOR_HANDLE swap_rtv(Dx12GeState &s, UINT index) noexcept {
    D3D12_CPU_DESCRIPTOR_HANDLE h = s.swap_rtv_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += static_cast<SIZE_T>(index) * s.swap_rtv_stride;
    return h;
}

std::uint32_t packed_texture_control(const GeGpuDrawDescriptor &draw, bool enabled) noexcept {
    return (draw.texture_function & 0xFFu) |
           (static_cast<std::uint32_t>(draw.texture_use_alpha ? 1u : 0u) << 8u) |
           (static_cast<std::uint32_t>(draw.texture_double_color ? 1u : 0u) << 16u) |
           (static_cast<std::uint32_t>(enabled ? 1u : 0u) << 24u);
}

std::uint32_t packed_alpha_control(const GeGpuDrawDescriptor &draw) noexcept {
    return static_cast<std::uint32_t>(draw.alpha_test_enabled ? 1u : 0u) |
           ((draw.alpha_function & 7u) << 8u) |
           ((draw.alpha_reference & 0xFFu) << 16u) |
           ((draw.alpha_mask & 0xFFu) << 24u);
}

Dx12PixelConstants make_pixel_constants(const GeGpuDrawDescriptor &draw,
                                        bool sampled_texture) noexcept {
    Dx12PixelConstants out{};
    out.alpha_control = packed_alpha_control(draw);
    out.texture_control = packed_texture_control(draw, sampled_texture);
    out.texture_env = draw.texture_env & 0x00FFFFFFu;
    out.fog_control = (draw.fog_color & 0x00FFFFFFu) |
        (static_cast<std::uint32_t>(draw.fog_enabled ? 0xFFu : 0u) << 24u);
    out.framebuffer_format = draw.framebuffer_format & 3u;
    return out;
}

Dx12UploadVertex make_upload_vertex(const GeGpuVertex &source) noexcept {
    return {source.x, source.y, source.z, source.w, source.rgba, source.u, source.v,
            source.fog_factor, source.q};
}

bool use_native_indices(std::size_t vertex_count, std::size_t index_count,
                        std::size_t vertex_stride) noexcept {
    enum class Mode { Disabled, Always, SmallerUpload };
    static const Mode mode = [] {
        const char *text = std::getenv("PSPRECOMP_DX12_NATIVE_INDEXED_DRAW");
        if (text == nullptr || *text == '\0' || std::strcmp(text, "0") == 0 ||
            std::strcmp(text, "false") == 0 || std::strcmp(text, "FALSE") == 0 ||
            std::strcmp(text, "off") == 0 || std::strcmp(text, "OFF") == 0)
            return Mode::Disabled;
        return std::strcmp(text, "auto") == 0 ? Mode::SmallerUpload : Mode::Always;
    }();
    if (mode == Mode::Disabled || index_count == 0u) return false;
    if (mode == Mode::Always) return true;
    // Reject sizes beyond the shared upload arena before multiplying.
    if (vertex_count >= index_count || index_count > kGeometryUploadCapacity / sizeof(std::uint32_t))
        return false;
    return (index_count - vertex_count) * vertex_stride > index_count * sizeof(std::uint32_t);
}

std::string hr_text(HRESULT hr, const char *where) {
    std::ostringstream out;
    out << where << " failed (HRESULT=0x" << std::hex << std::uppercase
        << static_cast<unsigned long>(hr) << ')';
    LPSTR message = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                        FORMAT_MESSAGE_IGNORE_INSERTS;
    if (FormatMessageA(flags, nullptr, static_cast<DWORD>(hr),
                       MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                       reinterpret_cast<LPSTR>(&message), 0u, nullptr) != 0u && message != nullptr) {
        std::string text(message);
        LocalFree(message);
        while (!text.empty() && (text.back() == '\r' || text.back() == '\n')) text.pop_back();
        if (!text.empty()) out << ": " << text;
    }
    return out.str();
}

void transition(ID3D12GraphicsCommandList *list, ID3D12Resource *resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept {
    if (before == after || list == nullptr || resource == nullptr) return;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    list->ResourceBarrier(1u, &barrier);
}

void prepare_target_for_render(Dx12GeState &s, Dx12FramebufferTarget &target) noexcept {
    if (target.msaa_color) {
        transition(s.list.Get(), target.msaa_color.Get(), target.msaa_state,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);
        target.msaa_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    } else {
        transition(s.list.Get(), target.color.Get(), target.color_state,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);
        target.color_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
}

void resolve_target_for_sampling(Dx12GeState &s, Dx12FramebufferTarget &target,
                                 bool resume_render) noexcept {
    if (target.msaa_color) {
        transition(s.list.Get(), target.msaa_color.Get(), target.msaa_state,
                   D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
        target.msaa_state = D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
        transition(s.list.Get(), target.color.Get(), target.color_state,
                   D3D12_RESOURCE_STATE_RESOLVE_DEST);
        target.color_state = D3D12_RESOURCE_STATE_RESOLVE_DEST;
        s.list->ResolveSubresource(target.color.Get(), 0u, target.msaa_color.Get(), 0u,
                                   kColorFormat);
        ++s.report.dx12_resolves;
        transition(s.list.Get(), target.color.Get(), target.color_state,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        target.color_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (resume_render) prepare_target_for_render(s, target);
    } else {
        transition(s.list.Get(), target.color.Get(), target.color_state,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        target.color_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }
}

void stop_backend_submissions(Dx12GeState &s) noexcept {
    s.enabled = false;
    s.direct_present_ok = false;
    s.texture_heap_reuse_blocked = true;
}

bool wait_for_fence(Dx12GeState &s, UINT64 value, std::string &error) noexcept {
    const Dx12PerfScope timing(s.report.perf_wait_for_frame_calls, s.report.perf_wait_for_frame_ns);
    if (value == 0u || !s.fence) return true;
    const auto completed = s.fence->GetCompletedValue();
    if (completed == UINT64_MAX) {
        stop_backend_submissions(s);
        error = "DirectX 12 device removed before GE fence completion";
        return false;
    }
    if (completed >= value) return true;
    HRESULT hr = s.fence->SetEventOnCompletion(value, s.fence_event);
    if (FAILED(hr)) {
        error = hr_text(hr, "ID3D12Fence::SetEventOnCompletion(GE frame)");
        return false;
    }
    const ULONGLONG deadline = GetTickCount64() + 5000u;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        const DWORD timeout = now < deadline ? static_cast<DWORD>(deadline - now) : 0u;
        const DWORD result = WaitForSingleObject(s.fence_event, timeout);
        const auto after_wait = s.fence->GetCompletedValue();
        if (after_wait != UINT64_MAX && after_wait >= value) return true;
        if (after_wait == UINT64_MAX) stop_backend_submissions(s);
        // A previous timed-out registration can still wake this event.
        if (after_wait != UINT64_MAX && result == WAIT_OBJECT_0 && timeout != 0u) continue;
        std::ostringstream out;
        out << "DirectX 12 frame fence wait failed/timed out (wait=" << result << ')';
        if (s.device) {
            const HRESULT removed = s.device->GetDeviceRemovedReason();
            if (FAILED(removed)) out << "; device removed reason=0x" << std::hex
                                     << static_cast<unsigned long>(removed);
        }
        error = out.str();
        return false;
    }
}

bool wait_for_gpu(Dx12GeState &s, std::string &error) noexcept {
    if (!s.queue || !s.fence) return true;
    const UINT64 value = s.next_fence++;
    HRESULT hr = s.queue->Signal(s.fence.Get(), value);
    if (FAILED(hr)) {
        stop_backend_submissions(s);
        error = hr_text(hr, "ID3D12CommandQueue::Signal(GE)");
        return false;
    }
    return wait_for_fence(s, value, error);
}

bool select_adapter(Dx12GeState &s, std::string &error) noexcept {
    const char *requested = std::getenv("PSPRECOMP_DX12_ADAPTER_LUID");
    const auto luid = requested ? std::strtoull(requested, nullptr, 10) : 0;
    for (UINT index = 0u;; ++index) {
        ComPtr<IDXGIAdapter1> candidate;
        HRESULT hr = s.factory->EnumAdapterByGpuPreference(
            index, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&candidate));
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(hr)) continue;
        DXGI_ADAPTER_DESC1 desc{};
        candidate->GetDesc1(&desc);
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u) continue;
        if (luid && std::bit_cast<std::uint64_t>(desc.AdapterLuid) != luid) continue;
        if (SUCCEEDED(D3D12CreateDevice(candidate.Get(), D3D_FEATURE_LEVEL_11_0,
                                         __uuidof(ID3D12Device), nullptr))) {
            s.adapter = candidate;
            char utf8[512]{};
            const int count = WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1,
                                                   utf8, static_cast<int>(sizeof(utf8)), nullptr, nullptr);
            s.adapter_name = count > 0 ? utf8 : "Direct3D 12 adapter";
            return true;
        }
    }
    error = luid ? "The requested adapter is unavailable for Direct3D 12"
                 : "No Direct3D 12-capable hardware adapter was found for the GE renderer";
    return false;
}

DXGI_FORMAT requested_depth_format(std::uint32_t bits) noexcept {
    if (bits <= 16u) return DXGI_FORMAT_D16_UNORM;
    if (bits <= 24u) return DXGI_FORMAT_D24_UNORM_S8_UINT;
    return DXGI_FORMAT_D32_FLOAT;
}

bool format_supports_depth(ID3D12Device *device, DXGI_FORMAT format) noexcept {
    if (device == nullptr) return false;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
    support.Format = format;
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))))
        return false;
    return (support.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL) != 0u;
}

void select_depth_and_msaa(Dx12GeState &s) noexcept {
    const RenderingConfiguration &rendering = vcs_configuration().rendering;
    s.depth_bits = rendering.depth_precision;
    s.depth_format = requested_depth_format(rendering.depth_precision);
    if (!format_supports_depth(s.device.Get(), s.depth_format)) {
        s.depth_format = DXGI_FORMAT_D32_FLOAT;
        s.depth_bits = 32u;
    }

    UINT requested = s.temporal.enabled ? 1u : static_cast<UINT>(std::clamp(rendering.msaa, 1u, 16u));
    if (requested != 1u && requested != 2u && requested != 4u &&
        requested != 8u && requested != 16u) requested = 1u;
    s.sample_count = 1u;
    s.sample_quality = 0u;
    for (UINT samples = requested; samples >= 2u; samples >>= 1u) {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS color{};
        color.Format = kColorFormat;
        color.SampleCount = samples;
        color.Flags = D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE;
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS depth{};
        depth.Format = s.depth_format;
        depth.SampleCount = samples;
        depth.Flags = D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_NONE;
        const bool color_ok = SUCCEEDED(s.device->CheckFeatureSupport(
            D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &color, sizeof(color))) &&
            color.NumQualityLevels != 0u;
        const bool depth_ok = SUCCEEDED(s.device->CheckFeatureSupport(
            D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &depth, sizeof(depth))) &&
            depth.NumQualityLevels != 0u;
        if (color_ok && depth_ok) {
            s.sample_count = samples;
            // Quality 0 is universally valid whenever NumQualityLevels > 0 and
            // avoids vendor-specific quality-mode assumptions.
            s.sample_quality = 0u;
            break;
        }
    }
    s.report.dx12_msaa_samples = s.sample_count;
    s.report.dx12_depth_bits = s.depth_bits;
}

D3D12_COMPARISON_FUNC depth_compare(std::uint32_t function) noexcept {
    switch (function & 7u) {
    case 0u: return D3D12_COMPARISON_FUNC_NEVER;
    case 1u: return D3D12_COMPARISON_FUNC_ALWAYS;
    case 2u: return D3D12_COMPARISON_FUNC_EQUAL;
    case 3u: return D3D12_COMPARISON_FUNC_NOT_EQUAL;
    case 4u: return D3D12_COMPARISON_FUNC_LESS;
    case 5u: return D3D12_COMPARISON_FUNC_LESS_EQUAL;
    case 6u: return D3D12_COMPARISON_FUNC_GREATER;
    case 7u: return D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    }
    return D3D12_COMPARISON_FUNC_ALWAYS;
}

std::size_t blend_variant(const GeGpuDrawDescriptor &draw) noexcept {
    if (!draw.blend_enabled || draw.clear_mode) return 0u;
    const std::uint32_t eq = draw.blend_equation & 7u;
    const std::uint32_t src = draw.blend_source_factor & 0xFu;
    const std::uint32_t dst = draw.blend_dest_factor & 0xFu;
    if (eq == 0u && src == 2u && dst == 3u) return 1u; // src alpha / inv src alpha
    if (eq == 0u && src == 10u && dst == 10u) {
        const std::uint32_t fs = draw.blend_fix_source & 0x00FFFFFFu;
        const std::uint32_t fd = draw.blend_fix_dest & 0x00FFFFFFu;
        if (fs == 0x00FFFFFFu && fd == 0u) return 2u; // replace
        if (fs == 0x00FFFFFFu && fd == 0x00FFFFFFu) return 3u; // additive
        bool complements = true;
        for (std::uint32_t shift = 0u; shift < 24u; shift += 8u)
            complements &= (((fs >> shift) & 0xFFu) + ((fd >> shift) & 0xFFu)) == 0xFFu;
        if (complements) return 4u; // blend factor / inverse blend factor
    }
    if (eq == 0u && src == 2u && dst == 10u &&
        (draw.blend_fix_dest & 0x00FFFFFFu) == 0x00FFFFFFu) return 5u;
    return 0u;
}

std::uint8_t color_write_mask(const GeGpuDrawDescriptor &draw) noexcept {
    std::uint8_t mask = 0u;
    for (std::uint32_t channel = 0u; channel < 4u; ++channel) {
        const std::uint32_t byte = (draw.color_write_mask >> (channel * 8u)) & 0xFFu;
        if (byte != 0xFFu) mask |= static_cast<std::uint8_t>(1u << channel);
    }
    // RGB565 has no stored alpha. Keep the host target's opaque alpha while
    // letting the fragment alpha reach the blend unit.
    if ((draw.framebuffer_format & 3u) == 0u) mask &= ~D3D12_COLOR_WRITE_ENABLE_ALPHA;
    return mask;
}

std::uint64_t pipeline_key(const GeGpuDrawDescriptor &draw) noexcept {
    std::uint64_t key = static_cast<std::uint64_t>(draw.depth_test_enabled ? 1u : 0u);
    key |= static_cast<std::uint64_t>(draw.depth_write_enabled ? 1u : 0u) << 1u;
    key |= static_cast<std::uint64_t>(draw.depth_function & 7u) << 2u;
    key |= static_cast<std::uint64_t>(blend_variant(draw) & 7u) << 5u;
    key |= static_cast<std::uint64_t>(color_write_mask(draw) & 0xFu) << 8u;
    return key;
}

bool hardware_transform_equal(const GeGpuHardwareTransform &a,
                              const GeGpuHardwareTransform &b) noexcept {
    // Only fields consumed by make_transform_constants() participate.  The
    // trailing accounting counters deliberately do not: two adjacent PRIMs can
    // have different logical batching statistics while still sharing identical
    // shader constants.  Explicit field comparison avoids relying on struct
    // padding with memcmp.
    return a.model_to_clip == b.model_to_clip &&
           a.model_to_view_z == b.model_to_view_z &&
           a.viewport_scale_x == b.viewport_scale_x &&
           a.viewport_scale_y == b.viewport_scale_y &&
           a.viewport_scale_z == b.viewport_scale_z &&
           a.viewport_center_x == b.viewport_center_x &&
           a.viewport_center_y == b.viewport_center_y &&
           a.viewport_center_z == b.viewport_center_z &&
           a.viewport_offset_x == b.viewport_offset_x &&
           a.viewport_offset_y == b.viewport_offset_y &&
           a.uv_scale_u == b.uv_scale_u && a.uv_scale_v == b.uv_scale_v &&
           a.uv_offset_u == b.uv_offset_u && a.uv_offset_v == b.uv_offset_v &&
           a.fog_end == b.fog_end && a.fog_slope == b.fog_slope &&
           a.depth_clip_enabled == b.depth_clip_enabled &&
           a.cull_enabled == b.cull_enabled &&
           a.accept_counter_clockwise == b.accept_counter_clockwise &&
           a.primitive == b.primitive &&
           a.vertex_color_affine == b.vertex_color_affine &&
           a.vertex_color_mul == b.vertex_color_mul &&
           a.vertex_color_add == b.vertex_color_add;
}

bool adjacent_batch_merge_compatible(const Dx12Batch &a, const Dx12Batch &b) noexcept {
    // Framebuffer-feedback draws have an exact snapshot boundary. Indexed lists
    // are mergeable too: append_or_merge_batch() rebases the new local indices
    // onto the previous batch's base vertex before extending the draw.
    if (a.framebuffer_feedback || b.framebuffer_feedback) return false;
    if (a.indexed != b.indexed) return false;
    if (a.packed_0115 != b.packed_0115) return false;
    // Raw-model tables carry a per-draw bone palette and raw byte offset.
    // Preserve their draw boundary until a dedicated model-state merge rule
    // has been proven equivalent.
    if (a.raw_model || b.raw_model) return false;
    if (a.first_vertex + a.vertex_count != b.first_vertex) return false;
    if (a.indexed && a.first_index + a.index_count != b.first_index) return false;
    if ((a.draw.framebuffer_address & 0x001FFFF0u) !=
        (b.draw.framebuffer_address & 0x001FFFF0u)) return false;
    if (a.hardware_transform != b.hardware_transform) return false;
    // Concatenating independent triangle strips would synthesize bridge
    // triangles between PRIMs. Only triangle-list batches may merge.
    if ((a.hardware_transform && a.transform.primitive != 3u) ||
        (b.hardware_transform && b.transform.primitive != 3u)) return false;
    if (pipeline_key(a.draw) != pipeline_key(b.draw)) return false;
    if (a.draw.texture_enabled != b.draw.texture_enabled) return false;
    if (a.draw.texture_enabled && texture_key(a.draw) != texture_key(b.draw)) return false;
    if (a.draw.scissor_x0 != b.draw.scissor_x0 || a.draw.scissor_y0 != b.draw.scissor_y0 ||
        a.draw.scissor_x1 != b.draw.scissor_x1 || a.draw.scissor_y1 != b.draw.scissor_y1)
        return false;
    if (blend_variant(a.draw) == 4u &&
        (a.draw.blend_fix_source & 0x00FFFFFFu) !=
        (b.draw.blend_fix_source & 0x00FFFFFFu)) return false;
    // Pixel state moved out of the vertex stream in 45.4, so merged draws must
    // share the exact root-constant state rather than merely a compatible PSO.
    const Dx12PixelConstants pa = make_pixel_constants(a.draw, a.draw.texture_enabled);
    const Dx12PixelConstants pb = make_pixel_constants(b.draw, b.draw.texture_enabled);
    if (std::memcmp(&pa, &pb, sizeof(pa)) != 0) return false;
    if (a.draw.texture_mipmap_enabled != b.draw.texture_mipmap_enabled ||
        a.draw.texture_mipmap_linear != b.draw.texture_mipmap_linear) return false;
    return !a.hardware_transform || hardware_transform_equal(a.transform, b.transform);
}

bool append_or_merge_batch(Dx12GeState &s, Dx12Batch batch) {
    static const bool merge_enabled = [] {
        const char *text = std::getenv("PSPRECOMP_DX12_BATCH_MERGE");
        return text == nullptr || (*text != '\0' && std::strcmp(text, "0") != 0 &&
               std::strcmp(text, "false") != 0 && std::strcmp(text, "FALSE") != 0 &&
               std::strcmp(text, "off") != 0 && std::strcmp(text, "OFF") != 0);
    }();
    if (merge_enabled && !s.batches.empty() && adjacent_batch_merge_compatible(s.batches.back(), batch)) {
        Dx12Batch &previous = s.batches.back();
        const bool counts_fit =
            batch.vertex_count <= std::numeric_limits<std::uint32_t>::max() - previous.vertex_count &&
            (!batch.indexed || batch.index_count <=
                std::numeric_limits<std::uint32_t>::max() - previous.index_count);
        bool indices_fit = counts_fit;
        std::size_t begin = 0u, end = 0u;
        std::uint32_t base_delta = 0u;
        if (indices_fit && batch.indexed) {
            base_delta = batch.first_vertex - previous.first_vertex;
            begin = batch.first_index;
            end = begin + batch.index_count;
            indices_fit = end <= s.indices.size();
            for (std::size_t i = begin; indices_fit && i < end; ++i)
                indices_fit = s.indices[i] <= std::numeric_limits<std::uint32_t>::max() - base_delta;
        }
        if (indices_fit) {
            if (batch.indexed) {
                for (std::size_t i = begin; i < end; ++i) s.indices[i] += base_delta;
                previous.index_count += batch.index_count;
            }
            previous.vertex_count += batch.vertex_count;
            previous.logical_draw_count += batch.logical_draw_count;
            return true;
        }
    }
    s.batches.push_back(std::move(batch));
    return false;
}

bool compile_shaders(Dx12GeState &s, std::string &error) noexcept {
    const char *shader = R"HLSL(
Texture2D<float4> SourceTexture : register(t0);
SamplerState SourceSampler : register(s0);
cbuffer DrawTransform : register(b0) {
    float4 TransformRow0;
    float4 TransformRow1;
    float4 TransformRow2;
    float4 TransformRow3;
    float4 ModelToViewZ;
    float4 UvScaleOffset;
    float4 FogParameters;
    uint4 TransformControl;
    float4 VertexColorMul;
    float4 VertexColorAdd;
};
cbuffer DrawPixelState : register(b1) {
    uint AlphaControlPacked;
    uint TextureControlPacked;
    uint TextureEnvPacked;
    uint FogControlPacked;
    uint FramebufferFormat;
    float3 CloudRight;
    float CloudInvProjectionX;
    float3 CloudUp;
    float CloudInvProjectionY;
    float3 CloudCameraPosition;
    float CloudTime;
    float CloudCoverage;
    float CloudOpacity;
    float CloudMarchSteps;
    float CloudEnabled;
};
struct VSIn {
    float4 position : POSITION;
    float4 color : COLOR0;
    float2 uv : TEXCOORD0;
    float q : TEXCOORD1;
    float fogFactor : FOG0;
};
struct VSOut {
    float4 position : SV_POSITION;
    float4 color : COLOR0;
    float2 uv : TEXCOORD0;
    float q : TEXCOORD1;
    float fogFactor : FOG0;
};
VSOut VSMain(VSIn input) {
    VSOut o;
    if (TransformControl.x == 1u) {
        float4 p = input.position;
        float clipW = dot(TransformRow3, p);
        if (abs(clipW) < 1.0e-12) clipW = 1.0;
        float clipZ = dot(TransformRow2, p);
        if (TransformControl.y == 0u) clipZ = clamp(clipZ, 0.0, clipW);
        o.position = float4(dot(TransformRow0, p), dot(TransformRow1, p), clipZ, clipW);
        o.uv = input.uv * UvScaleOffset.xy + UvScaleOffset.zw;
        float viewZ = dot(ModelToViewZ, p);
        o.fogFactor = saturate((viewZ + FogParameters.x) * FogParameters.y);
    } else if (TransformControl.x == 2u) {
        float clipW = input.position.w;
        if (abs(clipW) < 1.0e-12) clipW = 1.0;
        o.position = float4(
            (input.position.x * UvScaleOffset.x - 1.0 + TransformRow0.x) * clipW,
            (1.0 - input.position.y * UvScaleOffset.y - TransformRow0.y) * clipW,
            saturate(input.position.z * UvScaleOffset.z) * clipW,
            clipW);
        o.uv = input.uv;
        o.fogFactor = input.fogFactor;
    } else {
        o.position = input.position;
        o.uv = input.uv;
        o.fogFactor = input.fogFactor;
    }
    o.color = input.color;
    if (TransformControl.z != 0u) {
        float4 lit = saturate(o.color * VertexColorMul + VertexColorAdd);
        o.color = floor(lit * 255.0) * (1.0 / 255.0);
    }
    o.q = input.q;
    return o;
}

// Stage 45.4: direct GPU decode for VCS's dominant 10-byte PSP world vertex
// (vtype 0x000115). The CPU only snapshots the original bytes; conversion to
// float UV / RGBA8 / normalized XYZ is performed by the vertex shader.
struct VSInPacked0115 {
    uint2 uv8 : TEXCOORD2;
    uint color5551 : COLOR1;
    int2 positionXY : POSITION1;
    int positionZ : POSITION2;
};
float Expand5ToFloat(uint value) {
    value &= 31u;
    uint expanded = (value << 3u) | (value >> 2u);
    return float(expanded) * (1.0 / 255.0);
}
VSOut VSMainPacked0115(VSInPacked0115 input) {
    VSOut o;
    float3 model = float3(float2(input.positionXY), float(input.positionZ)) * (1.0 / 32768.0);
    float4 p = float4(model, 1.0);
    float clipW = dot(TransformRow3, p);
    if (abs(clipW) < 1.0e-12) clipW = 1.0;
    float clipZ = dot(TransformRow2, p);
    if (TransformControl.y == 0u) clipZ = clamp(clipZ, 0.0, clipW);
    o.position = float4(dot(TransformRow0, p), dot(TransformRow1, p), clipZ, clipW);
    float2 rawUv = float2(input.uv8) * (1.0 / 128.0);
    o.uv = rawUv * UvScaleOffset.xy + UvScaleOffset.zw;
    float viewZ = dot(ModelToViewZ, p);
    o.fogFactor = saturate((viewZ + FogParameters.x) * FogParameters.y);
    uint packed = input.color5551;
    o.color = float4(
        Expand5ToFloat(packed),
        Expand5ToFloat(packed >> 5u),
        Expand5ToFloat(packed >> 10u),
        (packed & 0x8000u) != 0u ? 1.0 : 0.0);
    if (TransformControl.z != 0u) {
        // Match the CPU path's per-channel RGBA8 clamp/truncation boundary.
        float4 lit = saturate(o.color * VertexColorMul + VertexColorAdd);
        o.color = floor(lit * 255.0) * (1.0 / 255.0);
    }
    o.q = 1.0;
    return o;
}

bool AlphaPass(uint fn, uint lhs, uint rhs) {
    switch (fn & 7u) {
        case 0u: return false;
        case 1u: return true;
        case 2u: return lhs == rhs;
        case 3u: return lhs != rhs;
        case 4u: return lhs < rhs;
        case 5u: return lhs <= rhs;
        case 6u: return lhs > rhs;
        case 7u: return lhs >= rhs;
    }
    return true;
}
float4 ApplyTextureFunction(float4 vertex, float4 textureValue, uint4 control, uint4 envBytes) {
    uint fn = control.x & 7u;
    bool useAlpha = control.y != 0u;
    bool doubleColor = control.z != 0u;
    float4 outColor = vertex;
    float3 env = float3(envBytes.xyz) / 255.0;
    if (fn == 0u) { // MODULATE
        outColor.rgb = vertex.rgb * textureValue.rgb;
        outColor.a = useAlpha ? vertex.a * textureValue.a : vertex.a;
    } else if (fn == 1u) { // DECAL
        float a = useAlpha ? textureValue.a : 1.0;
        outColor.rgb = lerp(vertex.rgb, textureValue.rgb, a);
        outColor.a = vertex.a;
    } else if (fn == 2u) { // BLEND
        outColor.rgb = lerp(vertex.rgb, env, textureValue.rgb);
        outColor.a = useAlpha ? vertex.a * textureValue.a : vertex.a;
    } else if (fn == 3u) { // REPLACE
        outColor = textureValue;
        if (!useAlpha) outColor.a = vertex.a;
    } else if (fn == 4u) { // ADD
        outColor.rgb = saturate(vertex.rgb + textureValue.rgb);
        outColor.a = useAlpha ? vertex.a * textureValue.a : vertex.a;
    }
    if (doubleColor) outColor.rgb = saturate(outColor.rgb * 2.0);
    return outColor;
}
float Quantize(float value, float levels) {
    return floor(saturate(value) * levels + 0.5) / levels;
}
float4 QuantizeFramebuffer(float4 color, uint format) {
    color = saturate(color);
    if ((format & 3u) == 0u) { // PSP GU_PSM_5650
        color.r = Quantize(color.r, 31.0);
        color.g = Quantize(color.g, 63.0);
        color.b = Quantize(color.b, 31.0);
    } else if ((format & 3u) == 1u) { // GU_PSM_5551
        color.rgb = float3(Quantize(color.r,31.0), Quantize(color.g,31.0), Quantize(color.b,31.0));
        color.a = color.a >= 0.5 ? 1.0 : 0.0;
    } else if ((format & 3u) == 2u) { // GU_PSM_4444
        color = float4(Quantize(color.r,15.0), Quantize(color.g,15.0),
                       Quantize(color.b,15.0), Quantize(color.a,15.0));
    }
    return color;
}
float4 PSMain(VSOut input) : SV_TARGET {
    const uint4 textureControl = uint4(TextureControlPacked & 0xFFu,
        (TextureControlPacked >> 8u) & 0xFFu, (TextureControlPacked >> 16u) & 0xFFu,
        (TextureControlPacked >> 24u) & 0xFFu);
    const uint4 textureEnv = uint4(TextureEnvPacked & 0xFFu,
        (TextureEnvPacked >> 8u) & 0xFFu, (TextureEnvPacked >> 16u) & 0xFFu, 0u);
    const uint4 fogControl = uint4(FogControlPacked & 0xFFu,
        (FogControlPacked >> 8u) & 0xFFu, (FogControlPacked >> 16u) & 0xFFu,
        (FogControlPacked >> 24u) & 0xFFu);
    const uint4 alphaControl = uint4(AlphaControlPacked & 0xFFu,
        (AlphaControlPacked >> 8u) & 0xFFu, (AlphaControlPacked >> 16u) & 0xFFu,
        (AlphaControlPacked >> 24u) & 0xFFu);
    float4 color = saturate(input.color);
    if (textureControl.w != 0u) {
        float q = abs(input.q) < 1.0e-20 ? 1.0 : input.q;
        float2 uv = input.uv / q;
        float4 texel = SourceTexture.Sample(SourceSampler, uv);
        color = ApplyTextureFunction(color, texel, textureControl, textureEnv);
    }
    if (fogControl.w != 0u) {
        float3 fog = float3(fogControl.xyz) / 255.0;
        color.rgb = lerp(fog, color.rgb, saturate(input.fogFactor));
    }
    if (alphaControl.x != 0u) {
        uint a = (uint)floor(saturate(color.a) * 255.0 + 0.5);
        uint mask = alphaControl.w;
        if (!AlphaPass(alphaControl.y, a & mask, alphaControl.z & mask)) discard;
    }
    return QuantizeFramebuffer(color, FramebufferFormat);
}
)HLSL";
    UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS;
    ComPtr<ID3DBlob> errors;
    HRESULT hr = D3DCompile(shader, std::strlen(shader), "VCSNativeDX12GE", nullptr, nullptr,
                            "VSMain", "vs_5_1", flags, 0u, &s.vertex_shader, &errors);
    if (FAILED(hr)) {
        error = errors ? std::string(static_cast<const char *>(errors->GetBufferPointer()), errors->GetBufferSize())
                       : hr_text(hr, "D3DCompile(DX12 GE VS)");
        return false;
    }
    errors.Reset();
    hr = D3DCompile(shader, std::strlen(shader), "VCSNativeDX12GE", nullptr, nullptr,
                    "VSMainPacked0115", "vs_5_1", flags, 0u,
                    &s.packed_0115_vertex_shader, &errors);
    if (FAILED(hr)) {
        error = errors ? std::string(static_cast<const char *>(errors->GetBufferPointer()), errors->GetBufferSize())
                       : hr_text(hr, "D3DCompile(DX12 GE packed 0115 VS)");
        return false;
    }
    if (raw_model_requested()) {
        errors.Reset();
        const std::string raw_model_shader = std::string(kRawModelShaderHlsl) + shader +
            kRawModelVertexEntryHlsl;
        hr = D3DCompile(raw_model_shader.data(), raw_model_shader.size(), "VCSNativeDX12GERawModel",
                        nullptr, nullptr, "VSMainRaw", "vs_5_1", flags, 0u,
                        &s.raw_model_vertex_shader, &errors);
        if (FAILED(hr)) {
            // The optional experiment must never prevent the ordinary DX12
            // backend from starting. Leave the raw shader unavailable; the
            // capability query below will route every draw through CPU decode.
            runtime_log_error("dx12 raw model shader",
                errors ? std::string(static_cast<const char *>(errors->GetBufferPointer()), errors->GetBufferSize())
                       : hr_text(hr, "D3DCompile(DX12 GE raw model VS)"));
            s.raw_model_vertex_shader.Reset();
        }
    }
    errors.Reset();
    errors.Reset();
    hr = D3DCompile(shader, std::strlen(shader), "VCSNativeDX12GE", nullptr, nullptr,
                    "PSMain", "ps_5_1", flags, 0u, &s.pixel_shader, &errors);
    if (FAILED(hr)) {
        error = errors ? std::string(static_cast<const char *>(errors->GetBufferPointer()), errors->GetBufferSize())
                       : hr_text(hr, "D3DCompile(DX12 GE PS)");
        return false;
    }

    const char *present = kCloudWorksPresentShaderHlsl;
    errors.Reset();
    hr = D3DCompile(present, std::strlen(present), "VCSNativeDX12GEPresent", nullptr, nullptr,
                    "PresentVS", "vs_5_1", flags, 0u, &s.present_vertex_shader, &errors);
    if (FAILED(hr)) {
        error = errors ? std::string(static_cast<const char *>(errors->GetBufferPointer()), errors->GetBufferSize())
                       : hr_text(hr, "D3DCompile(DX12 GE Present VS)");
        return false;
    }
    errors.Reset();
    hr = D3DCompile(present, std::strlen(present), "VCSNativeDX12GEPresent", nullptr, nullptr,
                    "PresentPS", "ps_5_1", flags, 0u, &s.present_pixel_shader, &errors);
    if (FAILED(hr)) {
        error = errors ? std::string(static_cast<const char *>(errors->GetBufferPointer()), errors->GetBufferSize())
                       : hr_text(hr, "D3DCompile(DX12 GE Present PS)");
        return false;
    }
    errors.Reset();
    // FXC emits X4000 false positives after aggressively inlining the original
    // CloudWorks nested march/atmosphere functions (their out parameters are
    // explicitly initialized). Keep warnings-as-errors for the host shaders,
    // but compile this faithful large port with the same optimisation and let
    // genuine HLSL errors remain fatal.
    const UINT cloud_flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
    hr = D3DCompile(present, std::strlen(present), "VCSNativeDX12GECloudMarch",
                    nullptr, nullptr, "CloudMarchPS", "ps_5_1", cloud_flags, 0u,
                    &s.cloud_target_pixel_shader, &errors);
    if (FAILED(hr)) {
        error = errors ? std::string(static_cast<const char *>(errors->GetBufferPointer()),
                                     errors->GetBufferSize())
                       : hr_text(hr, "D3DCompile(DX12 GE cloud target PS)");
        return false;
    }
    errors.Reset();
    hr = D3DCompile(present, std::strlen(present), "VCSNativeDX12GECloudTemporalResolve",
                    nullptr, nullptr, "CloudTemporalResolvePS", "ps_5_1", cloud_flags, 0u,
                    &s.cloud_resolve_pixel_shader, &errors);
    if (FAILED(hr)) {
        error = errors ? std::string(static_cast<const char *>(errors->GetBufferPointer()),
                                     errors->GetBufferSize())
                       : hr_text(hr, "D3DCompile(DX12 GE cloud temporal resolve PS)");
        return false;
    }
    errors.Reset();
    hr = D3DCompile(present, std::strlen(present), "VCSNativeDX12GECloudComposite",
                    nullptr, nullptr, "CloudCompositePS", "ps_5_1", flags, 0u,
                    &s.cloud_composite_pixel_shader, &errors);
    if (FAILED(hr)) {
        error = errors ? std::string(static_cast<const char *>(errors->GetBufferPointer()),
                                     errors->GetBufferSize())
                       : hr_text(hr, "D3DCompile(DX12 GE cloud composite PS)");
        return false;
    }
    return true;
}

bool create_root_signature(Dx12GeState &s, std::string &error) noexcept {
    D3D12_DESCRIPTOR_RANGE srv_range{};
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = 1u;
    srv_range.BaseShaderRegister = 0u;
    srv_range.RegisterSpace = 0u;
    srv_range.OffsetInDescriptorsFromTableStart = 0u;
    D3D12_DESCRIPTOR_RANGE sampler_range{};
    sampler_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    sampler_range.NumDescriptors = 1u;
    sampler_range.BaseShaderRegister = 0u;
    sampler_range.RegisterSpace = 0u;
    sampler_range.OffsetInDescriptorsFromTableStart = 0u;
    std::array<D3D12_DESCRIPTOR_RANGE, 2> raw_model_ranges{};
    raw_model_ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    raw_model_ranges[0].NumDescriptors = 1u;
    raw_model_ranges[0].BaseShaderRegister = 2u;
    raw_model_ranges[0].OffsetInDescriptorsFromTableStart = 0u;
    raw_model_ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    raw_model_ranges[1].NumDescriptors = 1u;
    raw_model_ranges[1].BaseShaderRegister = 4u;
    raw_model_ranges[1].OffsetInDescriptorsFromTableStart = 1u;
    const bool raw_model = raw_model_requested() && s.raw_model_vertex_shader != nullptr;
    std::array<D3D12_ROOT_PARAMETER, 5> parameters{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable.NumDescriptorRanges = 1u;
    parameters[0].DescriptorTable.pDescriptorRanges = &srv_range;
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[1].DescriptorTable.NumDescriptorRanges = 1u;
    parameters[1].DescriptorTable.pDescriptorRanges = &sampler_range;
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    // 40 DWORD root constants = four final clip rows + view-Z + UV + fog +
    // control + affine vertex-colour lighting. Still below the D3D12 root
    // signature 64-DWORD budget together with the descriptor tables/pixel state.
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[2].Constants.ShaderRegister = 0u;
    parameters[2].Constants.RegisterSpace = 0u;
    parameters[2].Constants.Num32BitValues = 40u;
    parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[3].Constants.ShaderRegister = 1u;
    parameters[3].Constants.RegisterSpace = 0u;
    // 5 draw-state DWORDs plus 16 cloud-present DWORDs. Together with the
    // 40-DWORD vertex transform and two descriptor tables this uses 63 of the
    // D3D12 root signature's 64 DWORD budget.
    parameters[3].Constants.Num32BitValues = 21u;
    parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    if (raw_model) {
        parameters[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[4].DescriptorTable.NumDescriptorRanges = static_cast<UINT>(raw_model_ranges.size());
        parameters[4].DescriptorTable.pDescriptorRanges = raw_model_ranges.data();
        parameters[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    }
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = raw_model ? static_cast<UINT>(parameters.size()) : 4u;
    desc.pParameters = parameters.data();
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ComPtr<ID3DBlob> blob, errors;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                              &blob, &errors);
    if (FAILED(hr)) {
        error = errors ? std::string(static_cast<const char *>(errors->GetBufferPointer()), errors->GetBufferSize())
                       : hr_text(hr, "D3D12SerializeRootSignature(DX12 GE)");
        return false;
    }
    hr = s.device->CreateRootSignature(0u, blob->GetBufferPointer(), blob->GetBufferSize(),
                                       IID_PPV_ARGS(&s.root_signature));
    if (FAILED(hr)) {
        error = hr_text(hr, "CreateRootSignature(DX12 GE)");
        return false;
    }
    return true;
}

bool ensure_frame_readback(Dx12GeState &s, std::string &error, UINT width = 0, UINT height = 0) {
    if (!width || !height) {
        width = s.composition_width;
        height = s.composition_height;
    }
    if (s.readback_buffer && s.readback_capacity >= s.readback_bytes &&
        s.readback_footprint.Footprint.Width == width &&
        s.readback_footprint.Footprint.Height == height) return true;
    D3D12_RESOURCE_DESC color{};
    color.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    color.Width = width;
    color.Height = height;
    color.DepthOrArraySize = 1u;
    color.MipLevels = 1u;
    color.Format = kColorFormat;
    color.SampleDesc.Count = 1u;
    color.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    color.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 bytes{};
    s.device->GetCopyableFootprints(&color, 0u, 1u, 0u, &footprint, nullptr, nullptr, &bytes);
    if (!s.readback_buffer || s.readback_capacity < bytes) {
        if (s.readback_buffer && !wait_for_gpu(s, error)) return false;
        D3D12_RESOURCE_DESC readback{};
        readback.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        readback.Width = std::max<UINT64>(bytes, 256u);
        readback.Height = 1u;
        readback.DepthOrArraySize = 1u;
        readback.MipLevels = 1u;
        readback.SampleDesc.Count = 1u;
        readback.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        ComPtr<ID3D12Resource> replacement;
        const HRESULT hr = s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &readback,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&replacement));
        if (FAILED(hr)) { error = hr_text(hr, "CreateCommittedResource(DX12 GE readback)"); return false; }
        s.readback_buffer = std::move(replacement);
        s.readback_capacity = readback.Width;
    }
    s.readback_footprint = footprint;
    s.readback_bytes = bytes;
    return true;
}

std::span<const std::byte> game_frame_readback(const Dx12GeState &s) noexcept {
    if (!s.published_readback_rgba.empty()) return s.published_readback_rgba;
    return s.frame_rgba;
}

void unmap_published_readback(Dx12GeState &s) noexcept {
    if (s.published_readback_rgba.empty()) return;
    const D3D12_RANGE no_write{0u, 0u};
    s.published_readback_buffer->Unmap(0u, &no_write);
    s.published_readback_rgba = {};
}

bool publish_completed_readback(Dx12GeState &s) noexcept {
    using Clock = Dx12PerfScope::Clock;
    const bool timed = Dx12PerfScope::timing_enabled();
    const auto started = timed ? Clock::now() : Clock::time_point{};
    void *mapped = nullptr;
    const D3D12_RANGE read_range{0u, static_cast<SIZE_T>(s.readback_bytes)};
    const auto result = s.readback_buffer->Map(0u, &read_range, &mapped);
    if (FAILED(result)) {
        runtime_log_error("dx12 ge readback", hr_text(result, "ID3D12Resource::Map"));
        return false;
    }
    const D3D12_RANGE no_write{0u, 0u};
    if (!mapped) {
        s.readback_buffer->Unmap(0u, &no_write);
        return false;
    }

    const auto &footprint = s.readback_footprint.Footprint;
    const std::size_t row_bytes = static_cast<std::size_t>(footprint.Width) * 4u;
    const auto *source = static_cast<const std::byte *>(mapped) + s.readback_footprint.Offset;
    const std::size_t frame_bytes = row_bytes * footprint.Height;
    static const bool mapped_readback = [] {
        const char *value = std::getenv("PSPRECOMP_DX12_MAPPED_FRAME_READBACK");
        return value != nullptr && std::strcmp(value, "1") == 0;
    }();
    if (mapped_readback && footprint.RowPitch == row_bytes && frame_bytes != 0u) {
        // The fence has completed. Keep this resource mapped for the consumer
        // and reuse the previous publication as the next GPU copy destination.
        unmap_published_readback(s);
        std::swap(s.published_readback_buffer, s.readback_buffer);
        std::swap(s.published_readback_capacity, s.readback_capacity);
        s.published_readback_rgba = {source, frame_bytes};
        if (timed)
            s.report.perf_readback_copy_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started).count();
        return true;
    }

    try {
        s.frame_rgba.resize(frame_bytes);
    } catch (const std::exception &error) {
        s.readback_buffer->Unmap(0u, &no_write);
        runtime_log_error("dx12 ge readback", error.what());
        return false;
    }
    for (UINT y = 0; y < footprint.Height; ++y)
        std::memcpy(s.frame_rgba.data() + static_cast<std::size_t>(y) * row_bytes,
                    source + static_cast<std::size_t>(y) * footprint.RowPitch, row_bytes);
    s.readback_buffer->Unmap(0u, &no_write);
    unmap_published_readback(s);
    s.published_readback_buffer.Reset();
    s.published_readback_capacity = 0u;
    if (timed)
        s.report.perf_readback_copy_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started).count();
    return true;
}

bool poll_window_readback(Dx12GeState &s, bool publish) noexcept {
    if (s.pending_readback_fence == 0u) return false;
    const auto completed = s.fence->GetCompletedValue();
    if (completed < s.pending_readback_fence || completed == std::numeric_limits<UINT64>::max()) return false;
    s.pending_readback_fence = 0u;
    if (!publish || !publish_completed_readback(s)) return false;

    s.report.presentation_width = s.readback_footprint.Footprint.Width;
    s.report.presentation_height = s.readback_footprint.Footprint.Height;
    s.report.game_frame_vblank = s.pending_readback_vblank;
    s.report.game_frame_readback_bytes = game_frame_readback(s).size();
    s.report.presented_framebuffer_target = s.pending_readback_target;
    return true;
}
bool create_targets(Dx12GeState &s, std::string &error) noexcept {
    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{};
    rtv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtv_desc.NumDescriptors = kFramebufferTargetCapacity;
    HRESULT hr = s.device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&s.rtv_heap));
    if (FAILED(hr)) { error = hr_text(hr, "CreateDescriptorHeap(DX12 GE RTV)"); return false; }
    s.rtv_stride = s.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    D3D12_DESCRIPTOR_HEAP_DESC dsv_desc{};
    dsv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dsv_desc.NumDescriptors = kFramebufferTargetCapacity;
    hr = s.device->CreateDescriptorHeap(&dsv_desc, IID_PPV_ARGS(&s.dsv_heap));
    if (FAILED(hr)) { error = hr_text(hr, "CreateDescriptorHeap(DX12 GE DSV)"); return false; }
    s.dsv_stride = s.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);

    D3D12_DESCRIPTOR_HEAP_DESC srv_desc{};
    srv_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    srv_desc.NumDescriptors = kSrvHeapCapacity;
    srv_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = s.device->CreateDescriptorHeap(&srv_desc, IID_PPV_ARGS(&s.srv_heap));
    if (FAILED(hr)) { error = hr_text(hr, "CreateDescriptorHeap(DX12 GE SRV)"); return false; }
    s.srv_stride = s.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    D3D12_DESCRIPTOR_HEAP_DESC sampler_desc{};
    sampler_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    sampler_desc.NumDescriptors = kSamplerCapacity;
    sampler_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hr = s.device->CreateDescriptorHeap(&sampler_desc, IID_PPV_ARGS(&s.sampler_heap));
    if (FAILED(hr)) { error = hr_text(hr, "CreateDescriptorHeap(DX12 GE sampler)"); return false; }
    s.sampler_stride = s.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

    // Descriptor zero is a valid black/null texture. Persistent framebuffer
    // targets and decoded PSP textures share the rest of the SRV heap.
    D3D12_SHADER_RESOURCE_VIEW_DESC null_srv{};
    null_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    null_srv.Format = kColorFormat;
    null_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    null_srv.Texture2D.MipLevels = 1u;
    s.device->CreateShaderResourceView(nullptr, &null_srv, srv_cpu(s, 0u));

    D3D12_SAMPLER_DESC default_sampler{};
    default_sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    default_sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    default_sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    default_sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    default_sampler.MinLOD = 0.0f;
    default_sampler.MaxLOD = D3D12_FLOAT32_MAX;
    default_sampler.MaxAnisotropy = 1u;
    default_sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    s.device->CreateSampler(&default_sampler, sampler_cpu(s, 0u));

    if (s.readback_enabled && !ensure_frame_readback(s, error)) return false;
    return true;
}

bool ensure_cloud_targets(Dx12GeState &s, std::string &error) noexcept {
    if (!vcs_configuration().volumetric_clouds.enabled) return true;
    const std::uint32_t divisor = std::clamp<std::uint32_t>(
        vcs_configuration().volumetric_clouds.downscale_div, 1u, 8u);
    std::uint32_t cloud_width = std::max(2u, (s.target_width + divisor - 1u) / divisor);
    std::uint32_t cloud_height = std::max(2u, (s.target_height + divisor - 1u) / divisor);
    cloud_width = (cloud_width + 1u) & ~1u;
    cloud_height = (cloud_height + 1u) & ~1u;
    if (s.next_rtv + 3u > kFramebufferTargetCapacity ||
        (s.cloud_resolve_srv_base[0] == 0u && s.next_srv + 7u > kSrvCapacity)) {
        error = "DX12 GE descriptor capacity exhausted by CloudWorks temporal targets";
        return false;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Format = kCloudFormat;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1u;
    const auto create_cloud_target = [&](CloudRenderTarget &target,
                                         std::uint32_t width,
                                         std::uint32_t height,
                                         const char *name) -> bool {
        target.width = width;
        target.height = height;
        target.rtv_index = s.next_rtv++;
        target.srv_index = allocate_target_srv(s);
        if (target.srv_index == 0u) {
            error = "DX12 GE SRV capacity exhausted by CloudWorks temporal targets";
            return false;
        }
        target.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        D3D12_RESOURCE_DESC image{};
        image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        image.Width = width;
        image.Height = height;
        image.DepthOrArraySize = 1u;
        image.MipLevels = 1u;
        image.Format = kCloudFormat;
        image.SampleDesc.Count = 1u;
        image.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        image.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_CLEAR_VALUE clear{};
        clear.Format = kCloudFormat;
        // Cloud buffers store premultiplied light + remaining transmittance.
        clear.Color[3] = 1.0f;
        const HRESULT create_hr = s.device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &image,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &clear,
            IID_PPV_ARGS(&target.image));
        if (FAILED(create_hr)) {
            error = hr_text(create_hr, name);
            return false;
        }
        s.device->CreateRenderTargetView(target.image.Get(), nullptr,
                                         rtv_cpu(s, target.rtv_index));
        s.device->CreateShaderResourceView(target.image.Get(), &srv,
                                           srv_cpu(s, target.srv_index));
        return true;
    };
    if (!create_cloud_target(s.cloud_history[0], cloud_width, cloud_height,
                             "Create CloudWorks history 0") ||
        !create_cloud_target(s.cloud_history[1], cloud_width, cloud_height,
                             "Create CloudWorks history 1") ||
        !create_cloud_target(s.cloud_march, cloud_width / 2u, cloud_height / 2u,
                             "Create CloudWorks sparse march"))
        return false;
    // Resolve needs t0=march and t1=the selected previous history in one
    // contiguous descriptor table. Duplicate the SRVs for each ping-pong side.
    for (std::uint32_t index = 0u; index < 2u; ++index) {
        if (s.cloud_resolve_srv_base[index] == 0u) {
            if (s.next_srv + 2u > kSrvCapacity) {
                error = "DX12 GE descriptor capacity exhausted by CloudWorks resolve SRVs";
                return false;
            }
            s.cloud_resolve_srv_base[index] = s.next_srv;
            s.next_srv += 2u;
        }
        s.device->CreateShaderResourceView(s.cloud_march.image.Get(), &srv,
                                           srv_cpu(s, s.cloud_resolve_srv_base[index]));
        s.device->CreateShaderResourceView(s.cloud_history[index].image.Get(), &srv,
                                           srv_cpu(s, s.cloud_resolve_srv_base[index] + 1u));
    }
    runtime_log_line("CloudWorks temporal buffers history=" +
                     std::to_string(cloud_width) + "x" + std::to_string(cloud_height) +
                     " march=" + std::to_string(cloud_width / 2u) + "x" +
                     std::to_string(cloud_height / 2u) + " (DownscaleDiv=" +
                     std::to_string(divisor) + ")");
    return true;
}

Dx12FramebufferTarget *find_framebuffer_target(Dx12GeState &s, std::uint32_t address) noexcept {
    const auto found = s.frame_targets.find(address & 0x001FFFF0u);
    return found == s.frame_targets.end() ? nullptr : &found->second;
}

const Dx12FramebufferTarget *find_framebuffer_target(const Dx12GeState &s,
                                                      std::uint32_t address) noexcept {
    const auto found = s.frame_targets.find(address & 0x001FFFF0u);
    return found == s.frame_targets.end() ? nullptr : &found->second;
}

Dx12FramebufferTarget *find_feedback_target(Dx12GeState &s, std::uint32_t texture_address) noexcept {
    using psprecomp::GuestMemory;
    const auto physical = GuestMemory::canonical(texture_address);
    // Target keys fold VRAM mirrors together. Check the memory region first:
    // a texture atlas in main RAM can have the same low bits as a framebuffer.
    if (physical < GuestMemory::kVramPhysicalBase ||
        physical >= GuestMemory::kVramPhysicalBase + GuestMemory::kVramAddressSpan)
        return nullptr;
    return find_framebuffer_target(s, physical);
}

void note_framebuffer_logical_extent(Dx12GeState &s, std::uint32_t address,
                                     std::uint32_t width, std::uint32_t height) noexcept {
    address &= 0x001FFFF0u;
    Dx12FramebufferTarget *target = find_framebuffer_target(s, address);
    if (target == nullptr) return;
    if (address == s.display_framebuffer) {
        target->logical_width = kReferenceWidth;
        target->logical_height = kReferenceHeight;
        return;
    }
    if (width != 0u) target->logical_width = std::max(target->logical_width, width);
    if (height != 0u) target->logical_height = std::max(target->logical_height, height);
}

bool create_framebuffer_target(Dx12GeState &s, Dx12FramebufferTarget &target, std::uint32_t address,
                               std::uint32_t width, std::uint32_t height, bool sample_depth,
                               std::string &error) {
    if (!s.device || !s.rtv_heap || !s.dsv_heap || !s.srv_heap ||
        s.next_rtv >= kFramebufferTargetCapacity || s.next_dsv >= kFramebufferTargetCapacity ||
        s.next_srv + (sample_depth ? 1u : 0u) >= kSrvCapacity) {
        error = "DX12 framebuffer target/descriptor capacity exhausted";
        return false;
    }

    target.address = address;
    target.width = width;
    target.height = height;
    target.rtv_index = s.next_rtv++;
    target.dsv_index = s.next_dsv++;
    target.srv_index = allocate_target_srv(s);
    if (target.srv_index == 0u) {
        error = "DX12 framebuffer target SRV descriptor capacity exhausted";
        return false;
    }

    D3D12_HEAP_PROPERTIES default_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    // The shader-readable color image is always single-sampled so texture
    // feedback and swapchain presentation never need Texture2DMS shaders.
    D3D12_RESOURCE_DESC color{};
    color.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    color.Width = width;
    color.Height = height;
    color.DepthOrArraySize = 1u;
    color.MipLevels = 1u;
    color.Format = kColorFormat;
    color.SampleDesc.Count = 1u;
    color.SampleDesc.Quality = 0u;
    color.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    color.Flags = s.sample_count == 1u ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
                                       : D3D12_RESOURCE_FLAG_NONE;
    D3D12_CLEAR_VALUE color_clear{};
    color_clear.Format = kColorFormat;
    color_clear.Color[3] = 1.0f;
    HRESULT hr = s.device->CreateCommittedResource(
        &default_heap, D3D12_HEAP_FLAG_NONE, &color,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        s.sample_count == 1u ? &color_clear : nullptr,
        IID_PPV_ARGS(&target.color));
    if (FAILED(hr)) { error = hr_text(hr, "CreateCommittedResource(DX12 framebuffer color)"); return false; }

    ID3D12Resource *rtv_resource = target.color.Get();
    if (s.sample_count > 1u) {
        D3D12_RESOURCE_DESC msaa = color;
        msaa.SampleDesc.Count = s.sample_count;
        msaa.SampleDesc.Quality = s.sample_quality;
        msaa.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        hr = s.device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &msaa,
                                                D3D12_RESOURCE_STATE_RENDER_TARGET,
                                                &color_clear, IID_PPV_ARGS(&target.msaa_color));
        if (FAILED(hr)) { error = hr_text(hr, "CreateCommittedResource(DX12 framebuffer MSAA color)"); return false; }
        target.msaa_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        rtv_resource = target.msaa_color.Get();
    }
    s.device->CreateRenderTargetView(rtv_resource, nullptr, rtv_cpu(s, target.rtv_index));

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Format = kColorFormat;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1u;
    s.device->CreateShaderResourceView(target.color.Get(), &srv, srv_cpu(s, target.srv_index));

    D3D12_RESOURCE_DESC depth{};
    depth.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    depth.Width = width;
    depth.Height = height;
    depth.DepthOrArraySize = 1u;
    depth.MipLevels = 1u;
    depth.Format = s.depth_format;
    if (sample_depth) {
        depth.Format = s.depth_format == DXGI_FORMAT_D16_UNORM ? DXGI_FORMAT_R16_TYPELESS :
                       s.depth_format == DXGI_FORMAT_D24_UNORM_S8_UINT ? DXGI_FORMAT_R24G8_TYPELESS :
                       DXGI_FORMAT_R32_TYPELESS;
    }
    depth.SampleDesc.Count = s.sample_count;
    depth.SampleDesc.Quality = s.sample_quality;
    depth.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    depth.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE depth_clear{};
    depth_clear.Format = s.depth_format;
    depth_clear.DepthStencil.Depth = 0.0f;
    depth_clear.DepthStencil.Stencil = 0u;
    hr = s.device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &depth,
                                            D3D12_RESOURCE_STATE_DEPTH_WRITE, &depth_clear,
                                            IID_PPV_ARGS(&target.depth));
    if (FAILED(hr)) { error = hr_text(hr, "CreateCommittedResource(DX12 framebuffer depth)"); return false; }
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = s.depth_format;
    dsv.ViewDimension = s.sample_count > 1u ? D3D12_DSV_DIMENSION_TEXTURE2DMS
                                            : D3D12_DSV_DIMENSION_TEXTURE2D;
    s.device->CreateDepthStencilView(target.depth.Get(), &dsv, dsv_cpu(s, target.dsv_index));
    if (sample_depth) {
        target.depth_srv_index = allocate_target_srv(s);
        if (target.depth_srv_index == 0u) {
            error = "DX12 framebuffer depth SRV descriptor capacity exhausted";
            return false;
        }
        srv.Format = s.depth_format == DXGI_FORMAT_D16_UNORM ? DXGI_FORMAT_R16_UNORM :
                     s.depth_format == DXGI_FORMAT_D24_UNORM_S8_UINT ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS :
                     DXGI_FORMAT_R32_FLOAT;
        s.device->CreateShaderResourceView(target.depth.Get(), &srv, srv_cpu(s, target.depth_srv_index));
    }

    target.color_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    return true;
}

bool ensure_framebuffer_target(Dx12GeState &s, std::uint32_t address, std::string &error) {
    address &= 0x001FFFF0u;
    if (auto *existing = find_framebuffer_target(s, address)) return existing->color != nullptr;
    const bool composition = address == kVcsComposedFramebuffer ||
        (s.temporal.reconstructing() &&
         (address == 0u || address == 0x00044000u || address == s.display_framebuffer));
    const bool world = address == kVcsWorldFramebuffer && s.temporal.reconstructing();
    const std::uint32_t width = world ? s.world_canvas_width
        : (composition ? s.composition_width : s.target_width);
    const std::uint32_t height = world ? s.world_canvas_height
        : (composition ? s.composition_height : s.target_height);
    const bool sample_depth = s.temporal.enabled && s.sample_count == 1u &&
        address == kVcsWorldFramebuffer;
    Dx12FramebufferTarget target{};
    if (!create_framebuffer_target(s, target, address, width, height, sample_depth, error)) return false;
    s.frame_targets.emplace(address, std::move(target));
    s.known_frame_targets.insert(address);
    s.report.framebuffer_targets_observed = s.known_frame_targets.size();
    s.report.dx12_native_framebuffer_targets = s.frame_targets.size();
    {
        std::ostringstream log;
        const auto created = s.frame_targets.find(address);
        log << "dx12 framebuffer target created address=0x" << std::hex << address
            << std::dec << " size=" << width << 'x' << height
            << " msaa=" << s.sample_count << " depth=" << s.depth_bits
            << " srv=" << (created != s.frame_targets.end() ? created->second.srv_index : 0u);
        runtime_log_line(log.str());
    }
    return true;
}

bool ensure_feedback_copy(Dx12GeState &s, Dx12FramebufferTarget &target,
                          std::string &error) noexcept {
    if (target.feedback_copy) return true;
    if (s.next_srv >= kSrvCapacity) {
        error = "DX12 feedback SRV descriptor capacity exhausted";
        return false;
    }
    D3D12_HEAP_PROPERTIES default_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC color{};
    color.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    color.Width = target.width;
    color.Height = target.height;
    color.DepthOrArraySize = 1u;
    color.MipLevels = 1u;
    color.Format = kColorFormat;
    color.SampleDesc.Count = 1u;
    color.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    color.Flags = D3D12_RESOURCE_FLAG_NONE;
    HRESULT hr = s.device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &color,
                                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                    nullptr, IID_PPV_ARGS(&target.feedback_copy));
    if (FAILED(hr)) { error = hr_text(hr, "CreateCommittedResource(DX12 feedback snapshot)"); return false; }
    target.feedback_srv_index = allocate_target_srv(s);
    if (target.feedback_srv_index == 0u) {
        error = "DX12 feedback SRV descriptor capacity exhausted";
        return false;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Format = kColorFormat;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1u;
    s.device->CreateShaderResourceView(target.feedback_copy.Get(), &srv,
                                       srv_cpu(s, target.feedback_srv_index));
    target.feedback_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    return true;
}

ComPtr<ID3D12PipelineState> create_pipeline(Dx12GeState &s,
                                            const GeGpuDrawDescriptor &draw,
                                            bool packed_0115, bool cull_enabled,
                                            bool accept_counter_clockwise,
                                            bool raw_model,
                                            std::string &error) noexcept {
    static const D3D12_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0u, DXGI_FORMAT_R32G32B32A32_FLOAT, 0u,
         static_cast<UINT>(offsetof(Dx12UploadVertex, x)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
        {"COLOR", 0u, DXGI_FORMAT_R8G8B8A8_UNORM, 0u,
         static_cast<UINT>(offsetof(Dx12UploadVertex, rgba)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
        {"TEXCOORD", 0u, DXGI_FORMAT_R32G32_FLOAT, 0u,
         static_cast<UINT>(offsetof(Dx12UploadVertex, u)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
        {"TEXCOORD", 1u, DXGI_FORMAT_R32_FLOAT, 0u,
         static_cast<UINT>(offsetof(Dx12UploadVertex, q)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
        {"FOG", 0u, DXGI_FORMAT_R32_FLOAT, 0u,
         static_cast<UINT>(offsetof(Dx12UploadVertex, fog_factor)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
    };
    static const D3D12_INPUT_ELEMENT_DESC packed_layout[] = {
        {"TEXCOORD", 2u, DXGI_FORMAT_R8G8_UINT, 0u, 0u,
         D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
        {"COLOR", 1u, DXGI_FORMAT_R16_UINT, 0u, 2u,
         D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
        {"POSITION", 1u, DXGI_FORMAT_R16G16_SINT, 0u, 4u,
         D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
        {"POSITION", 2u, DXGI_FORMAT_R16_SINT, 0u, 8u,
         D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0u},
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = s.root_signature.Get();
    ID3DBlob *vs = raw_model ? s.raw_model_vertex_shader.Get()
        : (packed_0115 ? s.packed_0115_vertex_shader.Get() : s.vertex_shader.Get());
    pso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pso.PS = {s.pixel_shader->GetBufferPointer(), s.pixel_shader->GetBufferSize()};
    pso.InputLayout = raw_model ? D3D12_INPUT_LAYOUT_DESC{nullptr, 0u}
        : (packed_0115
            ? D3D12_INPUT_LAYOUT_DESC{packed_layout, static_cast<UINT>(std::size(packed_layout))}
            : D3D12_INPUT_LAYOUT_DESC{layout, static_cast<UINT>(std::size(layout))});
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = cull_enabled ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
    // The transform's Y row is negated to convert the PSP framebuffer origin to
    // D3D's (see the row1 construction in the constant setup).  Mirroring an axis
    // reverses the screen-space winding of every triangle, so the guest's
    // front-face bit from GE command 0x9B must be inverted here.  The software
    // rasterizer classifies winding on the CPU, before that matrix, which is why
    // only the hardware path was affected: it culled the visible faces and kept
    // the hidden ones, dropping parts of models.
    pso.RasterizerState.FrontCounterClockwise = accept_counter_clockwise ? FALSE : TRUE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.BlendState.AlphaToCoverageEnable = FALSE;
    pso.BlendState.IndependentBlendEnable = FALSE;
    D3D12_RENDER_TARGET_BLEND_DESC blend{};
    blend.RenderTargetWriteMask = color_write_mask(draw);
    const std::size_t variant = blend_variant(draw);
    if (variant != 0u && variant != 2u) blend.BlendEnable = TRUE;
    blend.SrcBlend = D3D12_BLEND_ONE;
    blend.DestBlend = D3D12_BLEND_ZERO;
    blend.BlendOp = D3D12_BLEND_OP_ADD;
    blend.SrcBlendAlpha = D3D12_BLEND_ONE;
    blend.DestBlendAlpha = D3D12_BLEND_ZERO;
    blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    switch (variant) {
    case 1u:
        blend.SrcBlend = D3D12_BLEND_SRC_ALPHA;
        blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        blend.SrcBlendAlpha = D3D12_BLEND_ONE;
        blend.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        break;
    case 3u:
        blend.SrcBlend = D3D12_BLEND_ONE;
        blend.DestBlend = D3D12_BLEND_ONE;
        blend.SrcBlendAlpha = D3D12_BLEND_ONE;
        blend.DestBlendAlpha = D3D12_BLEND_ONE;
        break;
    case 4u:
        blend.SrcBlend = D3D12_BLEND_BLEND_FACTOR;
        blend.DestBlend = D3D12_BLEND_INV_BLEND_FACTOR;
        blend.SrcBlendAlpha = D3D12_BLEND_ONE;
        blend.DestBlendAlpha = D3D12_BLEND_ZERO;
        break;
    case 5u:
        blend.SrcBlend = D3D12_BLEND_SRC_ALPHA;
        blend.DestBlend = D3D12_BLEND_ONE;
        blend.SrcBlendAlpha = D3D12_BLEND_ONE;
        blend.DestBlendAlpha = D3D12_BLEND_ONE;
        break;
    default:
        break;
    }
    pso.BlendState.RenderTarget[0] = blend;
    pso.DepthStencilState.DepthEnable = draw.depth_test_enabled ? TRUE : FALSE;
    pso.DepthStencilState.DepthWriteMask = draw.depth_write_enabled
        ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = draw.depth_test_enabled
        ? depth_compare(draw.depth_function) : D3D12_COMPARISON_FUNC_ALWAYS;
    pso.DepthStencilState.StencilEnable = FALSE;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1u;
    pso.RTVFormats[0] = kColorFormat;
    pso.DSVFormat = s.depth_format;
    pso.SampleDesc.Count = s.sample_count;
    pso.SampleDesc.Quality = s.sample_quality;
    ComPtr<ID3D12PipelineState> pipeline;
    const HRESULT hr = s.device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pipeline));
    if (FAILED(hr)) {
        error = hr_text(hr, "CreateGraphicsPipelineState(DX12 GE)");
        return {};
    }
    return pipeline;
}

ID3D12PipelineState *pipeline_for(Dx12GeState &s, const GeGpuDrawDescriptor &draw,
                                  bool packed_0115, bool cull_enabled,
                                  bool accept_counter_clockwise, bool raw_model,
                                  std::string &error) noexcept {
    const std::uint64_t key = pipeline_key(draw) |
        (packed_0115 ? (std::uint64_t{1} << 63u) : 0u) |
        (cull_enabled ? (std::uint64_t{1} << 62u) : 0u) |
        (accept_counter_clockwise ? (std::uint64_t{1} << 61u) : 0u) |
        (raw_model ? (std::uint64_t{1} << 60u) : 0u);
    const auto found = s.pipelines.find(key);
    if (found != s.pipelines.end()) return found->second.Get();
    ComPtr<ID3D12PipelineState> pipeline = create_pipeline(
        s, draw, packed_0115, cull_enabled, accept_counter_clockwise, raw_model, error);
    if (!pipeline) return nullptr;
    ID3D12PipelineState *raw = pipeline.Get();
    s.pipelines.emplace(key, std::move(pipeline));
    s.report.unique_pipeline_keys = s.pipelines.size();
    s.report.graphics_pipeline_created = true;
    return raw;
}

D3D12_FILTER texture_filter(const GeGpuDrawDescriptor &draw) noexcept {
    const std::uint32_t af = std::clamp(vcs_configuration().rendering.anisotropic_filtering, 1u, 16u);
    if (af > 1u && draw.texture_mipmap_enabled) return D3D12_FILTER_ANISOTROPIC;
    const bool min_linear = draw.texture_min_linear;
    const bool mag_linear = draw.texture_mag_linear;
    const bool mip_linear = draw.texture_mipmap_enabled && draw.texture_mipmap_linear;
    if (!mip_linear) {
        if (min_linear && mag_linear) return D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        if (min_linear) return D3D12_FILTER_MIN_LINEAR_MAG_MIP_POINT;
        if (mag_linear) return D3D12_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT;
        return D3D12_FILTER_MIN_MAG_MIP_POINT;
    }
    if (min_linear && mag_linear) return D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    if (min_linear) return D3D12_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR;
    if (mag_linear) return D3D12_FILTER_MIN_POINT_MAG_MIP_LINEAR;
    return D3D12_FILTER_MIN_MAG_POINT_MIP_LINEAR;
}

std::uint64_t sampler_key(const GeGpuDrawDescriptor &draw) noexcept {
    std::uint64_t key = static_cast<std::uint64_t>(texture_filter(draw));
    key = hash_mix(key, draw.texture_clamp_u ? 1u : 0u);
    key = hash_mix(key, draw.texture_clamp_v ? 1u : 0u);
    key = hash_mix(key, draw.texture_level_mode);
    key = hash_mix(key, static_cast<std::uint32_t>(draw.texture_level_offset16));
    key = hash_mix(key, draw.texture_selected_level);
    key = hash_mix(key, draw.texture_max_level);
    return key;
}

std::uint32_t ensure_sampler(Dx12GeState &s, const GeGpuDrawDescriptor &draw) noexcept {
    const std::uint64_t key = sampler_key(draw);
    if (const auto found = s.sampler_cache.find(key); found != s.sampler_cache.end())
        return found->second;
    if (s.next_sampler >= kSamplerCapacity) return 0u;
    const std::uint32_t index = s.next_sampler++;
    D3D12_SAMPLER_DESC sampler{};
    sampler.Filter = texture_filter(draw);
    sampler.AddressU = draw.texture_clamp_u ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.AddressV = draw.texture_clamp_v ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MipLODBias = static_cast<float>(draw.texture_level_offset16) / 16.0f;
    sampler.MaxAnisotropy = std::clamp(vcs_configuration().rendering.anisotropic_filtering, 1u, 16u);
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.MinLOD = 0.0f;
    sampler.MaxLOD = static_cast<float>(std::max<std::uint32_t>(1u, draw.texture_max_level + 1u));
    if (draw.texture_level_mode == 1u) {
        const float level = static_cast<float>(draw.texture_selected_level);
        sampler.MinLOD = level;
        sampler.MaxLOD = level;
    }
    s.device->CreateSampler(&sampler, sampler_cpu(s, index));
    s.sampler_cache.emplace(key, index);
    s.report.texture_samplers_created = s.sampler_cache.size() + 1u;
    return index;
}

bool create_present_pipeline(Dx12GeState &s, std::string &error) noexcept {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = s.root_signature.Get();
    pso.VS = {s.present_vertex_shader->GetBufferPointer(), s.present_vertex_shader->GetBufferSize()};
    pso.PS = {s.present_pixel_shader->GetBufferPointer(), s.present_pixel_shader->GetBufferSize()};
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.DepthStencilState.DepthEnable = FALSE;
    pso.DepthStencilState.StencilEnable = FALSE;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1u;
    pso.RTVFormats[0] = kColorFormat;
    pso.SampleDesc.Count = 1u;
    const HRESULT hr = s.device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&s.present_pipeline));
    if (FAILED(hr)) {
        error = hr_text(hr, "CreateGraphicsPipelineState(DX12 GE present)");
        return false;
    }
    if (s.temporal.enabled && s.sample_count == 1u && !s.temporal.pipeline) {
        ComPtr<ID3DBlob> shader, errors;
        const HRESULT compiled = D3DCompile(kDx12TemporalShader, sizeof(kDx12TemporalShader) - 1u,
            "VCSNative DX12 temporal inputs", nullptr, nullptr, "MotionPS", "ps_5_1",
            D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0u, &shader, &errors);
        if (FAILED(compiled)) {
            error = errors ? static_cast<const char *>(errors->GetBufferPointer())
                           : hr_text(compiled, "MotionPS");
            return false;
        }
        auto temporal_pso = pso;
        temporal_pso.PS = {shader->GetBufferPointer(), shader->GetBufferSize()};
        temporal_pso.NumRenderTargets = 2u;
        temporal_pso.RTVFormats[0] = DXGI_FORMAT_R16G16_FLOAT;
        temporal_pso.RTVFormats[1] = DXGI_FORMAT_R32_FLOAT;
        const HRESULT created = s.device->CreateGraphicsPipelineState(
            &temporal_pso, IID_PPV_ARGS(&s.temporal.pipeline));
        if (FAILED(created)) {
            error = hr_text(created, "CreateGraphicsPipelineState(DX12 motion/depth)");
            return false;
        }
    }
    if (!s.temporal.reconstructing() &&
        vcs_configuration().rendering.fsr1 != Fsr1Quality::Off) {
        std::string source(kDx12FsrDefinesHlsl);
        source.append(reinterpret_cast<const char *>(kDx12FsrPortabilityHlsl),
                      sizeof(kDx12FsrPortabilityHlsl));
        source.append("\n");
        source.append(reinterpret_cast<const char *>(kDx12FsrFiltersHlsl),
                      sizeof(kDx12FsrFiltersHlsl));
        source.append(kDx12FsrShaderHlsl);
        const auto create_fsr_pipeline = [&](const char *entry, auto &pipeline) {
            ComPtr<ID3DBlob> shader, errors;
            const HRESULT compiled = D3DCompile(source.data(), source.size(),
                "VCSNative DX12 FSR 1", nullptr, nullptr, entry, "ps_5_1",
                D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u, &shader, &errors);
            if (FAILED(compiled)) {
                error = errors ? static_cast<const char *>(errors->GetBufferPointer())
                               : hr_text(compiled, entry);
                return false;
            }
            pso.PS = {shader->GetBufferPointer(), shader->GetBufferSize()};
            const HRESULT created = s.device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pipeline));
            if (FAILED(created)) error = hr_text(created, entry);
            return SUCCEEDED(created);
        };
        if (!create_fsr_pipeline("EasuPS", s.fsr_easu_pipeline) ||
            !create_fsr_pipeline("RcasPS", s.fsr_rcas_pipeline)) return false;
    }
    return true;
}

void release_swapchain_buffers(Dx12GeState &s) noexcept {
    for (auto &buffer : s.backbuffers) buffer.Reset();
}

void close_xefg_context(Dx12XeFg &xefg) {
    if (xefg.context) xefg.close(xefg.context);
    xefg.context = nullptr;
    xefg.proxy_active = false;
    xefg.composite_ready = false;
    xefg.world_epoch = 0;
    xefg.last_tagged_world = 0;
    xefg.last_present = {};
}

bool load_dx12_xefg(Dx12GeState &s) {
    auto &fg = s.xefg;
    fg.module = LoadLibraryExW(L"VcsDx12XeFgBridge.dll", nullptr,
        LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!fg.module) return false;
    fg.open = reinterpret_cast<Dx12XeFgOpen>(GetProcAddress(fg.module, "VcsXeFgOpen"));
    fg.create_swapchain = reinterpret_cast<Dx12XeFgCreateSwapchain>(
        GetProcAddress(fg.module, "VcsXeFgCreateSwapchain"));
    fg.begin = reinterpret_cast<Dx12XeFgBegin>(GetProcAddress(fg.module, "VcsXeFgBegin"));
    fg.tag = reinterpret_cast<Dx12XeFgTag>(GetProcAddress(fg.module, "VcsXeFgTag"));
    fg.before_present = reinterpret_cast<Dx12XeFgBeforePresent>(
        GetProcAddress(fg.module, "VcsXeFgBeforePresent"));
    fg.after_present = reinterpret_cast<Dx12XeFgAfterPresent>(
        GetProcAddress(fg.module, "VcsXeFgAfterPresent"));
    fg.close = reinterpret_cast<Dx12XeFgClose>(GetProcAddress(fg.module, "VcsXeFgClose"));
    if (!fg.open || !fg.create_swapchain || !fg.begin || !fg.tag ||
        !fg.before_present || !fg.after_present || !fg.close) return false;
    fg.context = fg.open(s.device.Get());
    return fg.context != nullptr;
}

bool create_swapchain_buffers(Dx12GeState &s, std::string &error) noexcept {
    for (UINT i = 0u; i < kFrameCount; ++i) {
        HRESULT hr = s.swapchain->GetBuffer(i, IID_PPV_ARGS(&s.backbuffers[i]));
        if (FAILED(hr)) { error = hr_text(hr, "IDXGISwapChain::GetBuffer(DX12 GE)"); return false; }
        s.device->CreateRenderTargetView(s.backbuffers[i].Get(), nullptr, swap_rtv(s, i));
    }
    return true;
}

bool ensure_swapchain(Dx12GeState &s, std::string &error) noexcept {
    if (s.native_window == nullptr) {
        error = "DX12 GE direct present has no active display window";
        return false;
    }
    RECT client{};
    if (!GetClientRect(s.native_window, &client)) {
        error = "GetClientRect failed for DX12 GE direct present";
        return false;
    }
    const std::uint32_t surface_width = static_cast<std::uint32_t>(std::max<LONG>(1, client.right - client.left));
    const std::uint32_t surface_height = static_cast<std::uint32_t>(std::max<LONG>(1, client.bottom - client.top));
    if (s.swapchain && s.swap_width == surface_width && s.swap_height == surface_height)
        return true;
    if (s.swapchain) {
        if (!wait_for_gpu(s, error)) return false;
        release_swapchain_buffers(s);
        const UINT resize_flags = s.swapchain_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
        const HRESULT hr = s.swapchain->ResizeBuffers(kFrameCount, surface_width, surface_height,
                                                       kColorFormat, resize_flags);
        if (FAILED(hr)) { error = hr_text(hr, "IDXGISwapChain::ResizeBuffers(DX12 GE)"); return false; }
        s.swap_width = surface_width;
        s.swap_height = surface_height;
        return create_swapchain_buffers(s, error);
    }
    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap.NumDescriptors = kFrameCount;
    HRESULT hr = s.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&s.swap_rtv_heap));
    if (FAILED(hr)) { error = hr_text(hr, "CreateDescriptorHeap(DX12 GE swap RTV)"); return false; }
    s.swap_rtv_stride = s.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = surface_width;
    desc.Height = surface_height;
    desc.Format = kColorFormat;
    desc.SampleDesc.Count = 1u;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = kFrameCount;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    BOOL tearing_supported = FALSE;
    if (SUCCEEDED(s.factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
        &tearing_supported, sizeof(tearing_supported))) && tearing_supported) {
        desc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }
    ComPtr<IDXGISwapChain1> swap1;
    if (s.xefg.requested) {
        if (!s.xefg.context) s.xefg.context = s.xefg.open(s.device.Get());
        s.xefg.proxy_active = s.xefg.context && s.xefg.create_swapchain(s.xefg.context,
            s.native_window, &desc, s.queue.Get(), s.factory.Get(), &s.swapchain);
        if (!s.xefg.proxy_active) {
            s.swapchain.Reset();
            close_xefg_context(s.xefg);
            s.xefg.requested = false;
            s.xefg.available = false;
            s.report.frame_generation_available = s.dlss_fg.supported;
            runtime_log_error("dx12 XeSS-FG", "proxy swap chain failed; using DXGI presentation");
        }
    }
    if (!s.swapchain) {
        hr = s.factory->CreateSwapChainForHwnd(s.queue.Get(), s.native_window,
                                              &desc, nullptr, nullptr, &swap1);
        if (FAILED(hr) && desc.Flags) {
            desc.Flags = 0u;
            hr = s.factory->CreateSwapChainForHwnd(s.queue.Get(), s.native_window,
                                                  &desc, nullptr, nullptr, &swap1);
        }
        if (FAILED(hr)) { error = hr_text(hr, "CreateSwapChainForHwnd(DX12 GE)"); return false; }
        hr = swap1.As(&s.swapchain);
        if (FAILED(hr)) { error = hr_text(hr, "Query IDXGISwapChain3(DX12 GE)"); return false; }
    }
    s.swapchain_tearing = (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0u;
    (void)s.factory->MakeWindowAssociation(s.native_window, DXGI_MWA_NO_ALT_ENTER);
    s.swap_width = surface_width;
    s.swap_height = surface_height;
    if (!create_swapchain_buffers(s, error)) return false;
    s.report.swapchain_active = true;
    runtime_log_line("dx12 ge direct swapchain created " + std::to_string(surface_width) + "x" +
                     std::to_string(surface_height));
    if (s.xefg.proxy_active) runtime_log_line("dx12 XeSS-FG proxy swapchain active");
    return true;
}

std::uint32_t present_sampler(Dx12GeState &s) noexcept {
    GeGpuDrawDescriptor draw{};
    const bool linear = vcs_configuration().display.upscale_filter == DisplayUpscaleFilter::Bilinear;
    draw.texture_min_linear = linear;
    draw.texture_mag_linear = linear;
    draw.texture_clamp_u = true;
    draw.texture_clamp_v = true;
    return ensure_sampler(s, draw);
}

std::uint32_t cloud_linear_sampler(Dx12GeState &s) noexcept {
    GeGpuDrawDescriptor draw{};
    draw.texture_min_linear = true;
    draw.texture_mag_linear = true;
    draw.texture_clamp_u = true;
    draw.texture_clamp_v = true;
    return ensure_sampler(s, draw);
}

bool create_cloud_root_signature(Dx12GeState &s, std::string &error) noexcept {
    D3D12_DESCRIPTOR_RANGE srv_range{};
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = 2u;
    srv_range.BaseShaderRegister = 0u;
    D3D12_DESCRIPTOR_RANGE sampler_range{};
    sampler_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    sampler_range.NumDescriptors = 1u;
    sampler_range.BaseShaderRegister = 0u;
    std::array<D3D12_ROOT_PARAMETER, 4> parameters{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[0].Constants.ShaderRegister = 0u;
    parameters[0].Constants.Num32BitValues = 40u;
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[1].DescriptorTable.NumDescriptorRanges = 1u;
    parameters[1].DescriptorTable.pDescriptorRanges = &srv_range;
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[2].DescriptorTable.NumDescriptorRanges = 1u;
    parameters[2].DescriptorTable.pDescriptorRanges = &sampler_range;
    parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[3].Constants.ShaderRegister = 2u;
    parameters[3].Constants.Num32BitValues = 20u;
    parameters[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = static_cast<UINT>(parameters.size());
    desc.pParameters = parameters.data();
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ComPtr<ID3DBlob> blob, errors;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                              &blob, &errors);
    if (FAILED(hr)) {
        error = errors ? std::string(static_cast<const char *>(errors->GetBufferPointer()),
                                     errors->GetBufferSize())
                       : hr_text(hr, "D3D12SerializeRootSignature(DX12 GE clouds)");
        return false;
    }
    hr = s.device->CreateRootSignature(0u, blob->GetBufferPointer(), blob->GetBufferSize(),
                                       IID_PPV_ARGS(&s.cloud_root_signature));
    if (FAILED(hr)) {
        error = hr_text(hr, "CreateRootSignature(DX12 GE clouds)");
        return false;
    }
    return true;
}

bool invert_cloud_matrix(const std::array<float, 16> &matrix,
                         std::array<double, 16> &inverse) noexcept {
    // Gauss-Jordan in double precision. GE projection matrices are small, but
    // the far plane can still make a float-only inverse needlessly fragile.
    double rows[4][8]{};
    double scale = 0.0;
    for (std::size_t row = 0u; row < 4u; ++row) {
        for (std::size_t column = 0u; column < 4u; ++column) {
            const double value = matrix[column * 4u + row];
            if (!std::isfinite(value)) return false;
            rows[row][column] = value;
            scale = std::max(scale, std::abs(value));
        }
        rows[row][4u + row] = 1.0;
    }
    if (!(scale > 0.0)) return false;
    const double epsilon = scale * 1.0e-12;
    for (std::size_t column = 0u; column < 4u; ++column) {
        std::size_t pivot = column;
        for (std::size_t row = column + 1u; row < 4u; ++row) {
            if (std::abs(rows[row][column]) > std::abs(rows[pivot][column]))
                pivot = row;
        }
        if (std::abs(rows[pivot][column]) <= epsilon) return false;
        if (pivot != column) {
            for (std::size_t entry = 0u; entry < 8u; ++entry)
                std::swap(rows[pivot][entry], rows[column][entry]);
        }
        const double divisor = rows[column][column];
        for (double &entry : rows[column]) entry /= divisor;
        for (std::size_t row = 0u; row < 4u; ++row) {
            if (row == column) continue;
            const double factor = rows[row][column];
            for (std::size_t entry = 0u; entry < 8u; ++entry)
                rows[row][entry] -= factor * rows[column][entry];
        }
    }
    std::array<double, 16> result{};
    for (std::size_t row = 0u; row < 4u; ++row) {
        for (std::size_t column = 0u; column < 4u; ++column) {
            const double value = rows[row][4u + column];
            if (!std::isfinite(value)) return false;
            result[column * 4u + row] = value;
        }
    }
    inverse = result;
    return true;
}

bool create_cloud_target_pipeline(Dx12GeState &s, std::string &error) noexcept {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = s.cloud_root_signature.Get();
    pso.VS = {s.present_vertex_shader->GetBufferPointer(),
              s.present_vertex_shader->GetBufferSize()};
    pso.PS = {s.cloud_target_pixel_shader->GetBufferPointer(),
              s.cloud_target_pixel_shader->GetBufferSize()};
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    auto &blend = pso.BlendState.RenderTarget[0];
    blend.BlendEnable = FALSE;
    blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.DepthStencilState.DepthEnable = FALSE;
    pso.DepthStencilState.StencilEnable = FALSE;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1u;
    pso.RTVFormats[0] = kCloudFormat;
    pso.SampleDesc.Count = 1u;
    const HRESULT hr = s.device->CreateGraphicsPipelineState(
        &pso, IID_PPV_ARGS(&s.cloud_target_pipeline));
    if (FAILED(hr)) {
        error = hr_text(hr, "CreateGraphicsPipelineState(DX12 GE cloud target)");
        return false;
    }
    return true;
}

bool create_cloud_resolve_pipeline(Dx12GeState &s, std::string &error) noexcept {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = s.cloud_root_signature.Get();
    pso.VS = {s.present_vertex_shader->GetBufferPointer(),
              s.present_vertex_shader->GetBufferSize()};
    pso.PS = {s.cloud_resolve_pixel_shader->GetBufferPointer(),
              s.cloud_resolve_pixel_shader->GetBufferSize()};
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.BlendState.RenderTarget[0].BlendEnable = FALSE;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.DepthStencilState.DepthEnable = FALSE;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1u;
    pso.RTVFormats[0] = kCloudFormat;
    pso.SampleDesc.Count = 1u;
    const HRESULT hr = s.device->CreateGraphicsPipelineState(
        &pso, IID_PPV_ARGS(&s.cloud_resolve_pipeline));
    if (FAILED(hr)) {
        error = hr_text(hr, "CreateGraphicsPipelineState(DX12 GE cloud temporal resolve)");
        return false;
    }
    return true;
}

bool create_cloud_composite_pipeline(Dx12GeState &s, std::string &error) noexcept {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = s.cloud_root_signature.Get();
    pso.VS = {s.present_vertex_shader->GetBufferPointer(),
              s.present_vertex_shader->GetBufferSize()};
    pso.PS = {s.cloud_composite_pixel_shader->GetBufferPointer(),
              s.cloud_composite_pixel_shader->GetBufferSize()};
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    auto &blend = pso.BlendState.RenderTarget[0];
    blend.BlendEnable = TRUE;
    blend.SrcBlend = D3D12_BLEND_ONE;
    blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    blend.BlendOp = D3D12_BLEND_OP_ADD;
    // Alpha in the PSP world framebuffer is composition metadata, not spare
    // storage for cloud opacity. Preserve it exactly; changing it makes the
    // later framebuffer/HUD composite treat clouds as foreground content.
    blend.SrcBlendAlpha = D3D12_BLEND_ZERO;
    blend.DestBlendAlpha = D3D12_BLEND_ONE;
    blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED |
                                  D3D12_COLOR_WRITE_ENABLE_GREEN |
                                  D3D12_COLOR_WRITE_ENABLE_BLUE;
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_EQUAL;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1u;
    pso.RTVFormats[0] = kColorFormat;
    pso.DSVFormat = s.depth_format;
    pso.SampleDesc.Count = s.sample_count;
    pso.SampleDesc.Quality = s.sample_quality;
    const HRESULT hr = s.device->CreateGraphicsPipelineState(
        &pso, IID_PPV_ARGS(&s.cloud_composite_pipeline));
    if (FAILED(hr)) {
        error = hr_text(hr, "CreateGraphicsPipelineState(DX12 GE cloud composite)");
        return false;
    }
    return true;
}

const CloudCameraCandidate *select_cloud_camera(const Dx12GeState &s) noexcept {
    if (s.display_framebuffer == 0u) return nullptr;
    std::vector<std::uint32_t> ancestors;
    ancestors.reserve(std::min<std::size_t>(s.frame_targets.size() + 1u,
                                             kFramebufferTargetCapacity));
    ancestors.push_back(s.display_framebuffer & 0x001FFFF0u);
    const auto contains = [&](std::uint32_t address) {
        address &= 0x001FFFF0u;
        return std::find(ancestors.begin(), ancestors.end(), address) != ancestors.end();
    };
    bool changed = true;
    while (changed && ancestors.size() < kFramebufferTargetCapacity) {
        changed = false;
        for (const Dx12Batch &batch : s.batches) {
            if (!batch.framebuffer_feedback) continue;
            const std::uint32_t source = batch.feedback_address & 0x001FFFF0u;
            const std::uint32_t destination = batch.draw.framebuffer_address & 0x001FFFF0u;
            if (source == destination || !contains(destination) || contains(source)) continue;
            ancestors.push_back(source);
            changed = true;
            if (ancestors.size() == kFramebufferTargetCapacity) break;
        }
    }

    // VCS' main 3D world surface is 0x00088000. Prefer it strictly over the
    // later display/HUD target; choosing the latter makes clouds cover the HUD
    // and every transparent entity regardless of the insertion boundary.
    const CloudCameraCandidate *best_world = nullptr;
    for (const CloudCameraCandidate &candidate : s.cloud_cameras) {
        if ((candidate.target & 0x001FFFF0u) != kVcsWorldFramebuffer ||
            candidate.occluding_weight == 0u)
            continue;
        if (best_world == nullptr ||
            candidate.occluding_weight > best_world->occluding_weight ||
            (candidate.occluding_weight == best_world->occluding_weight &&
             candidate.weight > best_world->weight))
            best_world = &candidate;
    }
    // Never fall back to a later framebuffer. Missing clouds are safer and
    // correctable; clouds composited over HUD/transparency are categorically
    // the wrong render phase.
    return best_world;
}

CloudShaderConstants cloud_present_constants(const Dx12GeState &s) noexcept {
    CloudShaderConstants out{};
    const auto &config = vcs_configuration().volumetric_clouds;
    if (!config.enabled || s.cloud_cameras.empty()) return out;
    const CloudCameraCandidate *camera = select_cloud_camera(s);
    if (camera == nullptr) return out;

    GeCloudCameraFrame frame{};
    if (!ge_cloud_camera_frame_from_view(camera->view, frame)) return out;
    const Dx12FramebufferTarget *target = find_framebuffer_target(s, camera->target);
    const float logical_width = static_cast<float>(std::max<std::uint32_t>(
        1u, target != nullptr ? target->logical_width : kReferenceWidth));
    const float logical_height = static_cast<float>(std::max<std::uint32_t>(
        1u, target != nullptr ? target->logical_height : kReferenceHeight));
    const float x_a = camera->viewport[0] * (2.0f / logical_width);
    const float y_a = camera->viewport[1] * (2.0f / logical_height);
    const float x_b = (camera->viewport[2] - camera->viewport[4]) *
                          (2.0f / logical_width) - 1.0f;
    const float y_b = (camera->viewport[3] - camera->viewport[5]) *
                          (2.0f / logical_height) - 1.0f;
    if (!std::isfinite(x_a) || !std::isfinite(y_a) ||
        std::abs(x_a) < 1.0e-6f || std::abs(y_a) < 1.0e-6f)
        return out;

    // Fold the GE viewport into projection exactly as make_transform_constants
    // does for native geometry. This eliminates the camera-relative drift that
    // came from treating raw P00/P11 as if every pass occupied the full target.
    std::array<float, 16> effective_projection{};
    for (std::size_t column = 0u; column < 4u; ++column) {
        const std::size_t base = column * 4u;
        effective_projection[base + 0u] =
            x_a * camera->projection[base + 0u] + x_b * camera->projection[base + 3u];
        effective_projection[base + 1u] =
            -y_a * camera->projection[base + 1u] - y_b * camera->projection[base + 3u];
        effective_projection[base + 2u] = camera->projection[base + 2u];
        effective_projection[base + 3u] = camera->projection[base + 3u];
    }
    std::array<double, 16> inverse_projection{};
    if (!invert_cloud_matrix(effective_projection, inverse_projection)) return out;

    const auto view_direction = [&](double ndc_x, double ndc_y,
                                    std::array<double, 3> &direction) {
        constexpr double clip_z = 0.5;
        const std::array<double, 4> clip{ndc_x, ndc_y, clip_z, 1.0};
        std::array<double, 4> point{};
        for (std::size_t row = 0u; row < 4u; ++row) {
            for (std::size_t column = 0u; column < 4u; ++column)
                point[row] += inverse_projection[column * 4u + row] * clip[column];
        }
        if (!std::isfinite(point[3]) || std::abs(point[3]) < 1.0e-12) return false;
        for (std::size_t axis = 0u; axis < 3u; ++axis) {
            direction[axis] = point[axis] / point[3];
            if (!std::isfinite(direction[axis])) return false;
        }
        return true;
    };
    std::array<double, 3> center_view{}, right_view{}, up_view{};
    if (!view_direction(0.0, 0.0, center_view) ||
        !view_direction(1.0, 0.0, right_view) ||
        !view_direction(0.0, 1.0, up_view)) return out;
    const auto to_world = [&](const std::array<double, 3> &value) {
        return std::array<double, 3>{
            frame.view_to_world[0] * value[0] + frame.view_to_world[1] * value[1] +
                frame.view_to_world[2] * value[2],
            frame.view_to_world[3] * value[0] + frame.view_to_world[4] * value[1] +
                frame.view_to_world[5] * value[2],
            frame.view_to_world[6] * value[0] + frame.view_to_world[7] * value[1] +
                frame.view_to_world[8] * value[2]};
    };
    const std::array<double, 3> center_world = to_world(center_view);
    const std::array<double, 3> right_world = to_world(right_view);
    const std::array<double, 3> up_world = to_world(up_view);
    for (std::size_t axis = 0u; axis < 3u; ++axis) {
        const double ray_right = right_world[axis] - center_world[axis];
        const double ray_up = up_world[axis] - center_world[axis];
        if (!std::isfinite(ray_right) || !std::isfinite(ray_up) ||
            !std::isfinite(center_world[axis])) return {};
        out.ray_right_time[axis] = static_cast<float>(ray_right);
        out.ray_up_seed[axis] = static_cast<float>(ray_up);
        out.ray_forward_opacity[axis] = static_cast<float>(center_world[axis]);
        out.camera_settings[axis] = camera->camera_position[axis];
    }
    // ProperShaders converts CTimer's milliseconds to seconds before setting
    // g_Time. Keep the same unit: both the stochastic march and the animated
    // density field use this value directly.
    out.ray_right_time[3] = static_cast<float>(s.frame_epoch) * (1.0f / 60.0f);
    out.ray_up_seed[3] = config.random_seed;
    out.ray_forward_opacity[3] = config.opacity;
    const std::uint32_t settings = std::clamp<std::uint32_t>(config.layers, 1u, 3u) |
        (std::clamp<std::uint32_t>(config.shadow_steps, 2u, 8u) << 8u) | 0x10000u;
    out.camera_settings[3] = std::bit_cast<float>(settings);
    out.coverage_speed = {config.coverage_low, config.coverage_mid,
                          config.coverage_high, config.speed};
    out.sun_direction_day = {config.sun_direction_x, config.sun_direction_y,
                             config.sun_direction_z, config.day_progression};
    out.sun_color_atmosphere = {config.sun_color_r, config.sun_color_g,
                                config.sun_color_b, config.atmosphere_density};
    out.cloud_color_mist = {config.cloud_base_color_r, config.cloud_base_color_g,
                            config.cloud_base_color_b, config.mist};
    out.fog_color_start = {config.fog_color_r, config.fog_color_g,
                           config.fog_color_b, config.fog_start};
    out.brightness_padding[0] = config.brightness;
    return out;
}

void record_clouds_into_world_target(Dx12GeState &s, Dx12FramebufferTarget &target,
                                     const CloudShaderConstants &clouds) noexcept {
    CloudShaderConstants draw_clouds = clouds;

    const std::uint32_t previous_index = s.cloud_history_index & 1u;
    const std::uint32_t current_index = 1u - previous_index;
    CloudRenderTarget &previous = s.cloud_history[previous_index];
    CloudRenderTarget &current = s.cloud_history[current_index];
    const auto &config = vcs_configuration().volumetric_clouds;

    float camera_delta_squared = 0.0f;
    if (s.cloud_history_valid) {
        for (std::size_t axis = 0u; axis < 3u; ++axis) {
            const float delta = draw_clouds.camera_settings[axis] - s.cloud_previous_camera[axis];
            camera_delta_squared += delta * delta;
        }
    }
    // VCS' third-person camera translates while orbiting the player. Reproject
    // ordinary translation against the physical cloud slabs in the shader and
    // reset only for an actual cut/teleport (50 world units in one frame).
    const bool camera_cut = s.cloud_history_valid && camera_delta_squared > 2500.0f;
    const bool full_current_frame = !s.cloud_history_valid || camera_cut;
    for (std::size_t axis = 0u; axis < 3u; ++axis)
        draw_clouds.brightness_padding[1u + axis] = s.cloud_history_valid
            ? s.cloud_previous_camera[axis] : draw_clouds.camera_settings[axis];
    constexpr std::array<std::array<float, 2>, 4> kBayerSlots{{
        {{0.0f, 0.0f}}, {{1.0f, 1.0f}}, {{1.0f, 0.0f}}, {{0.0f, 1.0f}}}};
    const auto &subpixel = kBayerSlots[s.cloud_temporal_frame & 3u];

    CloudTemporalConstants temporal{};
    const auto copy_previous_basis = [&](std::array<float, 4> &destination,
                                         std::size_t offset) {
        for (std::size_t axis = 0u; axis < 3u; ++axis)
            destination[axis] = s.cloud_history_valid
                ? s.cloud_previous_ray_basis[offset + axis]
                : (offset == 0u ? draw_clouds.ray_right_time[axis]
                   : offset == 3u ? draw_clouds.ray_up_seed[axis]
                                  : draw_clouds.ray_forward_opacity[axis]);
    };
    copy_previous_basis(temporal.previous_right_history, 0u);
    copy_previous_basis(temporal.previous_up_blend, 3u);
    copy_previous_basis(temporal.previous_forward_spatial, 6u);
    temporal.previous_right_history[3] =
        s.cloud_history_valid && !camera_cut ? 1.0f : 0.0f;
    temporal.previous_up_blend[3] = std::clamp(config.temporal_blend, 0.0f, 0.95f);
    temporal.previous_forward_spatial[3] =
        std::clamp(config.temporal_denoise * 0.012f, 0.0f, 0.25f);
    temporal.texel_subpixel = {
        1.0f / static_cast<float>(current.width),
        1.0f / static_cast<float>(current.height), subpixel[0], subpixel[1]};
    temporal.control = {
        full_current_frame ? 1.0f : 0.0f,
        config.temporal_clamp <= 0.0f ? 1000.0f
                                      : std::clamp(config.temporal_clamp * 2.0f,
                                                   0.5f, 16.0f),
        0.0f, 0.0f};

    ID3D12DescriptorHeap *heaps[]{s.srv_heap.Get(), s.sampler_heap.Get()};
    s.list->SetDescriptorHeaps(2u, heaps);
    s.list->SetGraphicsRootSignature(s.cloud_root_signature.Get());
    s.list->SetGraphicsRoot32BitConstants(0u, 40u, &draw_clouds, 0u);
    s.list->SetGraphicsRoot32BitConstants(3u, 20u, &temporal, 0u);
    s.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    constexpr float clear_cloud[4]{0.0f, 0.0f, 0.0f, 1.0f};
    const auto bind_cloud_target = [&](CloudRenderTarget &destination,
                                       bool clear) {
        transition(s.list.Get(), destination.image.Get(), destination.state,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);
        destination.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_cpu(s, destination.rtv_index);
        s.list->OMSetRenderTargets(1u, &rtv, FALSE, nullptr);
        if (clear) s.list->ClearRenderTargetView(rtv, clear_cloud, 0u, nullptr);
        const D3D12_VIEWPORT viewport{
            0.0f, 0.0f, static_cast<float>(destination.width),
            static_cast<float>(destination.height), 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(destination.width),
                                 static_cast<LONG>(destination.height)};
        s.list->RSSetViewports(1u, &viewport);
        s.list->RSSetScissorRects(1u, &scissor);
    };
    const auto make_shader_readable = [&](CloudRenderTarget &source) {
        transition(s.list.Get(), source.image.Get(), source.state,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        source.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    };

    if (full_current_frame) {
        bind_cloud_target(current, true);
        s.list->SetPipelineState(s.cloud_target_pipeline.Get());
        s.list->DrawInstanced(3u, 1u, 0u, 0u);
        make_shader_readable(current);
    } else {
        temporal.control[0] = 0.0f;
        s.list->SetGraphicsRoot32BitConstants(3u, 20u, &temporal, 0u);
        bind_cloud_target(s.cloud_march, true);
        s.list->SetPipelineState(s.cloud_target_pipeline.Get());
        s.list->DrawInstanced(3u, 1u, 0u, 0u);
        make_shader_readable(s.cloud_march);

        bind_cloud_target(current, true);
        s.list->SetPipelineState(s.cloud_resolve_pipeline.Get());
        s.list->SetGraphicsRootDescriptorTable(
            1u, srv_gpu(s, s.cloud_resolve_srv_base[previous_index]));
        s.list->SetGraphicsRootDescriptorTable(
            2u, sampler_gpu(s, cloud_linear_sampler(s)));
        s.list->DrawInstanced(3u, 1u, 0u, 0u);
        make_shader_readable(current);
    }

    static std::uint32_t temporal_trace_count = 0u;
    if (temporal_trace_count < 8u) {
        runtime_log_line("CLOUD_TEMPORAL frame=" + std::to_string(s.frame_epoch) +
                         " mode=" + (full_current_frame ? std::string("full")
                                                        : std::string("sparse")) +
                         " delta2=" + std::to_string(camera_delta_squared) +
                         " history=" + std::to_string(previous_index) + "->" +
                         std::to_string(current_index) + " bayer=" +
                         std::to_string(static_cast<unsigned>(subpixel[0])) + "," +
                         std::to_string(static_cast<unsigned>(subpixel[1])));
        ++temporal_trace_count;
    }

    s.cloud_history_index = current_index;
    ++s.cloud_temporal_frame;
    for (std::size_t axis = 0u; axis < 3u; ++axis) {
        s.cloud_previous_camera[axis] = draw_clouds.camera_settings[axis];
        s.cloud_previous_ray_basis[axis] = draw_clouds.ray_right_time[axis];
        s.cloud_previous_ray_basis[3u + axis] = draw_clouds.ray_up_seed[axis];
        s.cloud_previous_ray_basis[6u + axis] = draw_clouds.ray_forward_opacity[axis];
    }
    s.cloud_history_valid = true;

    prepare_target_for_render(s, target);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_cpu(s, target.rtv_index);
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsv_cpu(s, target.dsv_index);
    s.list->OMSetRenderTargets(1u, &rtv, FALSE, &dsv);
    const D3D12_VIEWPORT viewport{
        0.0f, 0.0f, static_cast<float>(target.width),
        static_cast<float>(target.height), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(target.width),
                             static_cast<LONG>(target.height)};
    s.list->RSSetViewports(1u, &viewport);
    s.list->RSSetScissorRects(1u, &scissor);
    s.list->SetPipelineState(s.cloud_composite_pipeline.Get());
    s.list->SetGraphicsRootSignature(s.cloud_root_signature.Get());
    s.list->SetGraphicsRoot32BitConstants(0u, 40u, &draw_clouds, 0u);
    temporal.control[0] = 0.0f;
    s.list->SetGraphicsRoot32BitConstants(3u, 20u, &temporal, 0u);
    s.list->SetGraphicsRootDescriptorTable(1u, srv_gpu(s, current.srv_index));
    s.list->SetGraphicsRootDescriptorTable(
        2u, sampler_gpu(s, cloud_linear_sampler(s)));
    s.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s.list->DrawInstanced(3u, 1u, 0u, 0u);
}

bool ensure_fsr_easu_target(Dx12GeState &s, UINT width, UINT height, std::string &error) {
    auto &target = s.fsr_easu_target;
    if (target.image && target.width == width && target.height == height) return true;
    if (target.image && !wait_for_gpu(s, error)) return false;
    if (!target.image && (s.next_rtv >= kFramebufferTargetCapacity || s.next_srv >= kSrvCapacity)) {
        error = "DX12 FSR 1 descriptor capacity exhausted";
        return false;
    }

    D3D12_RESOURCE_DESC info{};
    info.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    info.Width = width;
    info.Height = height;
    info.DepthOrArraySize = 1u;
    info.MipLevels = 1u;
    info.Format = kColorFormat;
    info.SampleDesc.Count = 1u;
    info.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    ComPtr<ID3D12Resource> image;
    const HRESULT hr = s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &info,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&image));
    if (FAILED(hr)) { error = hr_text(hr, "CreateCommittedResource(DX12 FSR 1)"); return false; }

    if (!target.image) {
        target.rtv_index = s.next_rtv++;
        target.srv_index = allocate_target_srv(s);
        if (target.srv_index == 0u) {
            error = "DX12 FSR 1 SRV descriptor capacity exhausted";
            return false;
        }
    }
    target.image = std::move(image);
    target.width = width;
    target.height = height;
    s.device->CreateRenderTargetView(target.image.Get(), nullptr, rtv_cpu(s, target.rtv_index));
    s.device->CreateShaderResourceView(target.image.Get(), nullptr, srv_cpu(s, target.srv_index));
    runtime_log_line("dx12 FSR 1 EASU+RCAS " + std::to_string(s.target_width) + "x" +
        std::to_string(s.target_height) + " -> " + std::to_string(width) + "x" +
        std::to_string(height));
    return true;
}

void set_present_viewport(Dx12GeState &s, PresentationRectangle rect) {
    const D3D12_VIEWPORT viewport{static_cast<float>(rect.x), static_cast<float>(rect.y),
        static_cast<float>(rect.width), static_cast<float>(rect.height), 0.0f, 1.0f};
    const D3D12_RECT scissor{rect.x, rect.y, rect.x + rect.width, rect.y + rect.height};
    s.list->RSSetViewports(1u, &viewport);
    s.list->RSSetScissorRects(1u, &scissor);
}

bool ensure_scene_resolve_root(Dx12GeState &s, std::string &error) {
    auto &temporal = s.temporal;
    if (temporal.resolve_root) return true;
    std::array<D3D12_DESCRIPTOR_RANGE, 3> ranges{};
    std::array<D3D12_ROOT_PARAMETER, 4> params{};
    for (UINT i = 0; i < ranges.size(); ++i) {
        ranges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[i].NumDescriptors = 1u;
        ranges[i].BaseShaderRegister = i;
        params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[i].DescriptorTable = {1u, &ranges[i]};
        params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[3].Constants = {0u, 0u, 6u};
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1u;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = static_cast<UINT>(params.size());
    desc.pParameters = params.data();
    desc.NumStaticSamplers = 1u;
    desc.pStaticSamplers = &sampler;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ComPtr<ID3DBlob> root, errors;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &root, &errors);
    if (FAILED(hr)) {
        error = errors ? static_cast<const char *>(errors->GetBufferPointer())
                       : hr_text(hr, "D3D12SerializeRootSignature(DX12 scene resolve)");
        return false;
    }
    hr = s.device->CreateRootSignature(0u, root->GetBufferPointer(), root->GetBufferSize(),
                                       IID_PPV_ARGS(&temporal.resolve_root));
    if (FAILED(hr)) error = hr_text(hr, "CreateRootSignature(DX12 scene resolve)");
    return SUCCEEDED(hr);
}

bool create_scene_pipeline(Dx12GeState &s, const char *source, std::size_t source_size,
                           const char *entry, DXGI_FORMAT color, DXGI_FORMAT second, bool write_depth,
                           ComPtr<ID3D12PipelineState> &pipeline, std::string &error) {
    if (!ensure_scene_resolve_root(s, error)) return false;
    ComPtr<ID3DBlob> shader, errors;
    HRESULT hr = D3DCompile(source, source_size, "VCSNative DX12 scene resolve", nullptr,
        nullptr, entry, "ps_5_1",
        D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0u, &shader, &errors);
    if (FAILED(hr)) {
        error = errors ? static_cast<const char *>(errors->GetBufferPointer())
                       : hr_text(hr, entry);
        return false;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = s.temporal.resolve_root.Get();
    pso.VS = {s.present_vertex_shader->GetBufferPointer(), s.present_vertex_shader->GetBufferSize()};
    pso.PS = {shader->GetBufferPointer(), shader->GetBufferSize()};
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.DepthStencilState.DepthEnable = write_depth;
    pso.DepthStencilState.DepthWriteMask = write_depth ? D3D12_DEPTH_WRITE_MASK_ALL
                                                       : D3D12_DEPTH_WRITE_MASK_ZERO;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = second == DXGI_FORMAT_UNKNOWN ? 1u : 2u;
    pso.RTVFormats[0] = color;
    pso.RTVFormats[1] = second;
    pso.DSVFormat = write_depth ? s.depth_format : DXGI_FORMAT_UNKNOWN;
    pso.SampleDesc.Count = 1u;
    hr = s.device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&pipeline));
    if (FAILED(hr)) error = hr_text(hr, entry);
    return SUCCEEDED(hr);
}

bool ensure_scene_texture(Dx12GeState &s, CloudRenderTarget &target, DXGI_FORMAT format,
                          UINT width, UINT height, std::string &error) {
    if (target.image && target.width == width && target.height == height) return true;
    if (target.image && !wait_for_gpu(s, error)) return false;
    if (!target.image && (s.next_rtv >= kFramebufferTargetCapacity || s.next_srv >= kSrvCapacity)) {
            error = "DX12 temporal descriptor capacity exhausted";
            return false;
    }
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = 1u;
    desc.Format = format;
    desc.SampleDesc.Count = 1u;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    ComPtr<ID3D12Resource> image;
    const HRESULT hr = s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
        &desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&image));
    if (FAILED(hr)) { error = hr_text(hr, "CreateCommittedResource(DX12 temporal image)"); return false; }
    if (!target.image) {
        target.rtv_index = s.next_rtv++;
        target.srv_index = allocate_target_srv(s);
        if (target.srv_index == 0u) {
            error = "DX12 temporal SRV descriptor capacity exhausted";
            return false;
        }
    }
    target.width = width;
    target.height = height;
    target.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    target.image = std::move(image);
    s.device->CreateRenderTargetView(target.image.Get(), nullptr, rtv_cpu(s, target.rtv_index));
    s.device->CreateShaderResourceView(target.image.Get(), nullptr, srv_cpu(s, target.srv_index));
    return true;
}

bool ensure_temporal_pipeline(Dx12GeState &s, std::string &error) {
    if (s.temporal.pipeline) return true;
    if (!s.present_vertex_shader || !s.root_signature) {
        error = "DX12 base shaders unavailable for temporal motion pipeline";
        return false;
    }
    ComPtr<ID3DBlob> shader, errors;
    const HRESULT compiled = D3DCompile(kDx12TemporalShader, sizeof(kDx12TemporalShader) - 1u,
        "VCSNative DX12 temporal inputs", nullptr, nullptr, "MotionPS", "ps_5_1",
        D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0u, &shader, &errors);
    if (FAILED(compiled)) {
        error = errors ? static_cast<const char *>(errors->GetBufferPointer())
                       : hr_text(compiled, "MotionPS");
        return false;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = s.root_signature.Get();
    pso.VS = {s.present_vertex_shader->GetBufferPointer(),
              s.present_vertex_shader->GetBufferSize()};
    pso.PS = {shader->GetBufferPointer(), shader->GetBufferSize()};
    pso.SampleMask = UINT_MAX;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.DepthStencilState.DepthEnable = FALSE;
    pso.DepthStencilState.StencilEnable = FALSE;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 2u;
    pso.RTVFormats[0] = DXGI_FORMAT_R16G16_FLOAT;
    pso.RTVFormats[1] = DXGI_FORMAT_R32_FLOAT;
    pso.SampleDesc.Count = 1u;
    const HRESULT created = s.device->CreateGraphicsPipelineState(
        &pso, IID_PPV_ARGS(&s.temporal.pipeline));
    if (FAILED(created)) {
        error = hr_text(created, "CreateGraphicsPipelineState(DX12 motion/depth)");
        return false;
    }
    return true;
}

bool create_temporal_targets(Dx12GeState &s, std::string &error) {
    auto &temporal = s.temporal;
    if (!ensure_scene_texture(s, temporal.motion, DXGI_FORMAT_R16G16_FLOAT, s.target_width, s.target_height, error) ||
        !ensure_scene_texture(s, temporal.depth, DXGI_FORMAT_R32_FLOAT, s.target_width, s.target_height, error))
        return false;
    if (!temporal.diagnostic || temporal.probe) return true;

    UINT64 offset = 0;
    ID3D12Resource *inputs[]{temporal.motion.image.Get(), temporal.depth.image.Get()};
    for (unsigned i = 0; i < 2; ++i) {
        const D3D12_RESOURCE_DESC info = inputs[i]->GetDesc();
        UINT64 bytes = 0;
        s.device->GetCopyableFootprints(&info, 0u, 1u, offset, &temporal.footprint[i],
                                        nullptr, nullptr, &bytes);
        offset += bytes;
        offset = (offset + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1u) &
                 ~UINT64(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1u);
    }
    temporal.probe_bytes = offset;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = temporal.probe_bytes;
    buffer.Height = 1u;
    buffer.DepthOrArraySize = 1u;
    buffer.MipLevels = 1u;
    buffer.SampleDesc.Count = 1u;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const HRESULT hr = s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
        &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&temporal.probe));
    if (FAILED(hr)) error = hr_text(hr, "CreateCommittedResource(DX12 temporal probe)");
    return SUCCEEDED(hr);
}

bool load_dx12_dlss(Dx12GeState &s) {
    auto &temporal = s.temporal;
    DXGI_ADAPTER_DESC1 adapter{};
    if (FAILED(s.adapter->GetDesc1(&adapter)) || adapter.VendorId != 0x10deu) return false;
    temporal.dlss_module = LoadLibraryExW(L"VcsDx12DlssBridge.dll", nullptr,
        LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!temporal.dlss_module) return false;
    const auto supported = reinterpret_cast<Dx12DlssSupported>(
        GetProcAddress(temporal.dlss_module, "VcsDx12DlssSupported"));
    temporal.dlss_initialize = reinterpret_cast<Dx12DlssInitialize>(
        GetProcAddress(temporal.dlss_module, "VcsDx12DlssInitialize"));
    temporal.dlss_evaluate = reinterpret_cast<Dx12DlssEvaluate>(
        GetProcAddress(temporal.dlss_module, "VcsDx12DlssEvaluate"));
    temporal.dlss_release_feature = reinterpret_cast<Dx12DlssReleaseFeature>(
        GetProcAddress(temporal.dlss_module, "VcsDx12DlssReleaseFeature"));
    temporal.dlss_shutdown = reinterpret_cast<Dx12DlssShutdown>(
        GetProcAddress(temporal.dlss_module, "VcsDx12DlssShutdown"));
    temporal.dlss_close_process = reinterpret_cast<Dx12DlssShutdown>(
        GetProcAddress(temporal.dlss_module, "VcsDx12DlssCloseProcess"));

    auto &fg = s.dlss_fg;
    fg.query_supported = reinterpret_cast<Dx12DlssFgSupported>(
        GetProcAddress(temporal.dlss_module, "VcsDx12DlssFgSupported"));
    fg.initialize = reinterpret_cast<Dx12DlssFgInitialize>(
        GetProcAddress(temporal.dlss_module, "VcsDx12DlssFgInitialize"));
    fg.evaluate = reinterpret_cast<Dx12DlssFgEvaluate>(
        GetProcAddress(temporal.dlss_module, "VcsDx12DlssFgEvaluate"));
    fg.shutdown = reinterpret_cast<Dx12DlssFgShutdown>(
        GetProcAddress(temporal.dlss_module, "VcsDx12DlssFgShutdown"));
    fg.close_process = reinterpret_cast<Dx12DlssFgShutdown>(
        GetProcAddress(temporal.dlss_module, "VcsDx12DlssFgCloseProcess"));

    const auto directory = vcs_configuration().source_path.parent_path().wstring();
    if (fg.query_supported && fg.initialize && fg.evaluate && fg.shutdown) {
        fg.supported = fg.query_supported(s.adapter.Get(), directory.c_str(), &s.report.dlss_fg_support_code);
        s.report.dlss_fg_supported = fg.supported;
        if (!fg.supported && !fg.logged_unavailable) {
            fg.logged_unavailable = true;
            runtime_log_line("dx12 NVIDIA DLSS-FG unavailable on adapter (NGX support=" +
                std::to_string(s.report.dlss_fg_support_code) +
                "; requires RTX 40/50 hardware Optical Flow); using XeSS-FG provider");
        }
    }
    return supported && temporal.dlss_initialize && temporal.dlss_evaluate && temporal.dlss_shutdown &&
           supported(s.adapter.Get(), directory.c_str());
}

void compute_dx12_render_dimensions(Dx12GeState &s, const VcsConfiguration &config,
                                    InternalResolutionDimensions &internal_out,
                                    InternalResolutionDimensions &target_out) {
    auto &temporal = s.temporal;
    const auto internal = resolve_internal_resolution(config.rendering);
    internal_out = internal;
    auto dims = internal;
    if (temporal.reconstructing() || config.rendering.fsr1 != Fsr1Quality::Off) {
        auto display = config.display;
        if (display.fullscreen) display.resolution_mode = DisplayResolutionMode::Desktop;
        const auto output = resolve_display_surface_dimensions(display);
        const auto fsr_ratio = [](Fsr1Quality quality) {
            return quality == Fsr1Quality::Balanced ? 1.7f : quality == Fsr1Quality::Quality ? 1.5f : 1.3f;
        };
        if (temporal.reconstructing()) {
            const float ratio = temporal.fsr_quality != Fsr1Quality::Off ? fsr_ratio(temporal.fsr_quality) :
                temporal.dlss_quality == DlssQuality::Balanced ? 1.724f :
                temporal.dlss_quality == DlssQuality::Quality ? 1.5f : 1.0f;
            const auto sizes = dx12_upscale_dimensions(output.width, output.height, ratio,
                kReferenceWidth, kReferenceHeight);
            s.composition_width = sizes.composition_width;
            s.composition_height = sizes.composition_height;
            temporal.upscale_output_width = sizes.upscale_output_width;
            temporal.upscale_output_height = sizes.upscale_output_height;
            s.world_canvas_width = sizes.world_canvas_width;
            s.world_canvas_height = sizes.world_canvas_height;
            s.composed_canvas_width = sizes.composed_canvas_width;
            s.composed_canvas_height = sizes.composed_canvas_height;
            dims.width = sizes.target_width;
            dims.height = sizes.target_height;
        } else {
            const float ratio = fsr_ratio(config.rendering.fsr1);
            dims.width = std::max(kReferenceWidth, static_cast<UINT>(output.width / ratio + 0.5f));
            dims.height = std::max(kReferenceHeight, static_cast<UINT>(output.height / ratio + 0.5f));
        }
    }
    s.target_width = std::max<std::uint32_t>(1u, dims.width);
    s.target_height = std::max<std::uint32_t>(1u, dims.height);
    if (!temporal.reconstructing()) {
        s.composition_width = s.target_width;
        s.composition_height = s.target_height;
        s.world_canvas_width = s.target_width;
        s.world_canvas_height = s.target_height;
        s.composed_canvas_width = s.target_width;
        s.composed_canvas_height = s.target_height;
        if (temporal.dlss_context) {
            temporal.upscale_output_width = s.target_width * 3u / 2u;
            temporal.upscale_output_height = s.target_height * 3u / 2u;
        }
    }
    target_out = dims;
}

bool initialize_dx12_dlss(Dx12GeState &s, std::string &error) {
    auto &temporal = s.temporal;
    if (!s.report.dlss_available) { error = "DX12 DLSS bridge or adapter is unavailable"; return false; }
    if (temporal.dlss_context) return true;
    const auto directory = vcs_configuration().source_path.parent_path().wstring();
    temporal.dlss_context = temporal.dlss_initialize(s.device.Get(), directory.c_str());
    if (!temporal.dlss_context) { error = "DX12 NGX initialization failed"; return false; }
    return true;
}

bool ensure_dlss_fg_targets(Dx12GeState &s, std::string &error) {
    auto &fg = s.dlss_fg;
    if (!s.swap_width || !s.swap_height) return false;
    D3D12_HEAP_PROPERTIES default_heap{};
    default_heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    if (!fg.real_backbuffer || fg.real_width != s.swap_width || fg.real_height != s.swap_height) {
        if (fg.real_backbuffer && !wait_for_gpu(s, error)) return false;
        if (!fg.real_backbuffer && s.next_rtv >= kFramebufferTargetCapacity) {
            error = "DX12 DLSS-FG RTV descriptor capacity exhausted";
            return false;
        }
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = s.swap_width;
        desc.Height = s.swap_height;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = kColorFormat;
        desc.SampleDesc.Count = 1u;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ComPtr<ID3D12Resource> resource;
        const HRESULT hr = s.device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE,
            &desc, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&resource));
        if (FAILED(hr)) { error = hr_text(hr, "CreateCommittedResource(DX12 DLSS-FG real)"); return false; }
        if (!fg.real_backbuffer) fg.real_rtv_index = s.next_rtv++;
        fg.real_backbuffer = std::move(resource);
        fg.real_width = s.swap_width;
        fg.real_height = s.swap_height;
        s.device->CreateRenderTargetView(fg.real_backbuffer.Get(), nullptr, rtv_cpu(s, fg.real_rtv_index));
    }
    if (!fg.interp_backbuffer || fg.interp_width != s.swap_width || fg.interp_height != s.swap_height) {
        if (fg.interp_backbuffer && !wait_for_gpu(s, error)) return false;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = s.swap_width;
        desc.Height = s.swap_height;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = kColorFormat;
        desc.SampleDesc.Count = 1u;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ComPtr<ID3D12Resource> resource;
        const HRESULT hr = s.device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE,
            &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&resource));
        if (FAILED(hr)) { error = hr_text(hr, "CreateCommittedResource(DX12 DLSS-FG interp)"); return false; }
        fg.interp_backbuffer = std::move(resource);
        fg.interp_width = s.swap_width;
        fg.interp_height = s.swap_height;
    }
    if (!fg.disable_flag) {
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = 256u;
        desc.Height = 1u;
        desc.DepthOrArraySize = 1u;
        desc.MipLevels = 1u;
        desc.Format = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count = 1u;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const HRESULT hr = s.device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE,
            &desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&fg.disable_flag));
        if (FAILED(hr)) { error = hr_text(hr, "CreateCommittedResource(DX12 DLSS-FG flag)"); return false; }
    }
    return true;
}

bool ensure_frame_generation_resources(Dx12GeState &s, std::string &error) {
    if (s.sample_count != 1u) {
        error = "A geração de quadros requer MSAA desligado no DirectX 12.";
        return false;
    }
    s.temporal.enabled = true;
    if (!ensure_temporal_pipeline(s, error) ||
        !create_temporal_targets(s, error) ||
        !ensure_scene_resolve_root(s, error))
        return false;
    if (auto *world = find_framebuffer_target(s, kVcsWorldFramebuffer);
        world != nullptr && world->depth_srv_index == 0u) {
        if (!wait_for_gpu(s, error)) return false;
        const auto saved_logical_w = world->logical_width;
        const auto saved_logical_h = world->logical_height;
        const auto saved_w = world->width;
        const auto saved_h = world->height;
        const auto saved_epoch = world->last_render_epoch;
        recycle_target_srv_idle(s, world->srv_index);
        recycle_target_srv_idle(s, world->feedback_srv_index);
        recycle_target_srv_idle(s, world->depth_srv_index);
        *world = {};
        if (!create_framebuffer_target(s, *world, kVcsWorldFramebuffer, saved_w, saved_h, true, error))
            return false;
        world->logical_width = saved_logical_w;
        world->logical_height = saved_logical_h;
        world->last_render_epoch = saved_epoch;
    }
    if (!ensure_scene_texture(s, s.xefg.scene_color, kColorFormat, s.world_canvas_width, s.world_canvas_height, error))
        return false;
    if (!s.xefg.inputs_pipeline &&
        !create_scene_pipeline(s, kDx12XeFgSceneShader, sizeof(kDx12XeFgSceneShader) - 1u,
            "XeFgInputsPS", DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_FLOAT, false, s.xefg.inputs_pipeline, error))
        return false;
    if (!s.xefg.color_pipeline &&
        !create_scene_pipeline(s, kDx12XeFgSceneShader, sizeof(kDx12XeFgSceneShader) - 1u,
            "XeFgColorPS", kColorFormat, DXGI_FORMAT_UNKNOWN, false, s.xefg.color_pipeline, error))
        return false;
    return true;
}

bool configure_frame_generation(Dx12GeState &s, bool enabled, std::string &error) {
    auto &dlss = s.dlss_fg;
    const auto provider = dx12_frame_provider(enabled, dlss.supported, s.xefg.available, [&] {
        if (dlss.context) return true;
        const auto directory = vcs_configuration().source_path.parent_path().wstring();
        dlss.context = dlss.initialize(s.device.Get(), directory.c_str());
        if (dlss.context) return true;
        dlss.supported = false;
        s.report.dlss_fg_supported = false;
        s.report.frame_generation_available = s.xefg.available;
        runtime_log_line(s.xefg.available ? "dx12 NVIDIA DLSS-FG init failed; falling back to XeSS-FG"
                                          : "dx12 NVIDIA DLSS-FG init failed; frame generation unavailable");
        return false;
    });
    const bool active = provider != Dx12FrameProvider::Off;
    if (active && !ensure_frame_generation_resources(s, error)) return false;
    s.temporal.enabled = s.temporal.diagnostic || s.temporal.reconstructing() || active;
    const bool use_xess = provider == Dx12FrameProvider::XeSS;
    const bool use_dlss = provider == Dx12FrameProvider::Dlss;
    // Release the old proxy before selecting its replacement. Live changes and
    // a full reconfiguration must use the same order, including NGX fallback.
    const bool replace = s.swapchain && (s.xefg.requested != use_xess || dlss.requested != use_dlss);
    const HWND window = s.native_window;
    if (replace) ge_gpu_backend_set_native_window(nullptr);
    s.xefg.requested = use_xess;
    dlss.requested = use_dlss;
    if (!use_xess) close_xefg_context(s.xefg);
    if (replace) ge_gpu_backend_set_native_window(window);
    return true;
}

bool create_upscale_targets(Dx12GeState &s, std::string &error) {
    auto &temporal = s.temporal;
    D3D12_RESOURCE_DESC output{};
    output.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    output.Width = temporal.upscale_output_width;
    output.Height = temporal.upscale_output_height;
    output.DepthOrArraySize = 1u;
    output.MipLevels = 1u;
    output.Format = kColorFormat;
    output.SampleDesc.Count = 1u;
    output.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    const HRESULT hr = s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
        &output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&temporal.upscale_output));
    if (FAILED(hr)) { error = hr_text(hr, "CreateCommittedResource(DX12 upscaler output)"); return false; }
    temporal.upscale_output_srv = allocate_target_srv(s);
    if (temporal.upscale_output_srv == 0u) {
        error = "DX12 upscaler descriptor capacity exhausted";
        return false;
    }
    s.device->CreateShaderResourceView(temporal.upscale_output.Get(), nullptr,
        srv_cpu(s, temporal.upscale_output_srv));

    if (temporal.reconstructing() &&
        ((!temporal.resolve_pipeline &&
          !create_scene_pipeline(s, kDx12ResolveSceneShader, sizeof(kDx12ResolveSceneShader) - 1u,
              "ResolveScenePS", kColorFormat, DXGI_FORMAT_UNKNOWN, true, temporal.resolve_pipeline, error)) ||
         !create_framebuffer_target(s, temporal.composed_world, kVcsWorldFramebuffer,
             s.composed_canvas_width, s.composed_canvas_height, false, error))) return false;
    if (!temporal.diagnostic) return true;
    s.device->GetCopyableFootprints(&output, 0u, 1u, 0u, &temporal.upscale_footprint,
                                   nullptr, nullptr, &temporal.upscale_probe_bytes);
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = temporal.upscale_probe_bytes;
    buffer.Height = 1u;
    buffer.DepthOrArraySize = 1u;
    buffer.MipLevels = 1u;
    buffer.SampleDesc.Count = 1u;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const HRESULT probe_hr = s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
        &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&temporal.upscale_probe));
    if (FAILED(probe_hr)) error = hr_text(probe_hr, "CreateCommittedResource(DX12 upscaler readback)");
    return SUCCEEDED(probe_hr);
}

void resolve_reconstructed_world(Dx12GeState &s, const Dx12FramebufferTarget &world,
                                 const std::array<float, 2> &jitter) {
    auto &temporal = s.temporal;
    auto &destination = temporal.composed_world;
    transition(s.list.Get(), temporal.upscale_output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    prepare_target_for_render(s, destination);
    const auto rtv = rtv_cpu(s, destination.rtv_index);
    const auto dsv = dsv_cpu(s, destination.dsv_index);
    s.list->OMSetRenderTargets(1u, &rtv, FALSE, &dsv);
    s.list->SetGraphicsRootSignature(temporal.resolve_root.Get());
    ID3D12DescriptorHeap *heaps[]{s.srv_heap.Get()};
    s.list->SetDescriptorHeaps(1u, heaps);
    s.list->SetGraphicsRootDescriptorTable(0u, srv_gpu(s, temporal.upscale_output_srv));
    s.list->SetGraphicsRootDescriptorTable(1u, srv_gpu(s, world.srv_index));
    s.list->SetGraphicsRootDescriptorTable(2u, srv_gpu(s, temporal.depth.srv_index));
    s.list->SetGraphicsRoot32BitConstants(3u, 2u, jitter.data(), 0u);
    s.list->SetPipelineState(temporal.resolve_pipeline.Get());
    set_present_viewport(s, {0, 0, static_cast<int>(temporal.upscale_output_width),
                             static_cast<int>(temporal.upscale_output_height)});
    s.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s.list->DrawInstanced(3u, 1u, 0u, 0u);
    s.list->OMSetRenderTargets(0u, nullptr, FALSE, nullptr);
    resolve_target_for_sampling(s, destination, false);
    transition(s.list.Get(), temporal.upscale_output.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    destination.logical_width = world.logical_width;
    destination.logical_height = world.logical_height;
    destination.last_render_epoch = world.last_render_epoch;
}

void evaluate_upscaler(Dx12GeState &s, Dx12FramebufferTarget &world,
                       const CloudCameraCandidate &camera, const std::array<float, 2> &jitter,
                       bool reset, bool readback) {
    auto &temporal = s.temporal;
    const bool use_fsr = temporal.fsr_quality != Fsr1Quality::Off;
    const bool use_dlss = !use_fsr && temporal.dlss_context && temporal.dlss_evaluate &&
        (temporal.dlss_quality != DlssQuality::Off || temporal.diagnostic);
    if (!use_dlss && !use_fsr) return;
    resolve_target_for_sampling(s, world, false);
    ID3D12Resource *inputs[]{world.color.Get(), temporal.depth.image.Get(), temporal.motion.image.Get()};
    for (auto *image : inputs)
        transition(s.list.Get(), image, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    auto *output = temporal.upscale_output.Get();
    const auto render_width = std::min(s.target_width, world.width);
    const auto render_height = std::min(s.target_height, world.height);
    const auto output_width = temporal.upscale_output_width;
    const auto output_height = temporal.upscale_output_height;
    const char *label = use_fsr ? "dx12 FSR temporal" : "dx12 DLSS";
    std::string error;
    bool evaluated = false;
    if (use_fsr) {
        const auto &p = camera.projection;
        const float first = std::abs(p[14] / (-p[11] - p[10]));
        const float second = std::abs(p[14] / (p[11] - p[10]));
        const float near_plane = std::clamp(std::min(first, second), 0.01f, 10.0f);
        const float far_plane = std::clamp(std::max(first, second), near_plane + 1.0f, 10000.0f);
        const float fov = 2.0f * std::atan(1.0f / std::abs(p[5]));
        const auto now = std::chrono::steady_clock::now();
        const float ms = reset ? 16.67f : std::clamp(
            std::chrono::duration<float, std::milli>(now - temporal.last_evaluation).count(), 1.0f, 100.0f);
        temporal.last_evaluation = now;
        const Dx12FsrFrame frame{inputs[0], inputs[1], inputs[2], output, render_width, render_height,
            output_width, output_height, jitter[0], jitter[1], ms, near_plane, far_plane, fov, reset};
        evaluated = temporal.fsr.evaluate(s.list.Get(), frame, error);
    } else {
        const Dx12DlssFrame frame{inputs[0], inputs[1], inputs[2], output, render_width, render_height,
            output_width, output_height, jitter[0], jitter[1], static_cast<unsigned>(temporal.dlss_quality), reset};
        evaluated = temporal.dlss_evaluate(temporal.dlss_context, s.list.Get(), &frame);
        if (!evaluated) error = "NGX rejected the world inputs";
    }
    if (evaluated) {
        ++temporal.upscale_frames;
        if (temporal.upscale_frames == 1 || temporal.upscale_frames % 120 == 0)
            runtime_log_line(std::string(label) + " evaluated world frame=" + std::to_string(temporal.upscale_frames) +
                " output=" + std::to_string(output_width) + "x" + std::to_string(output_height));
        if (readback && temporal.upscale_probe) {
            transition(s.list.Get(), output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                       D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION source{output, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            D3D12_TEXTURE_COPY_LOCATION destination{temporal.upscale_probe.Get(),
                                                   D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            destination.PlacedFootprint = temporal.upscale_footprint;
            s.list->CopyTextureRegion(&destination, 0u, 0u, 0u, &source, nullptr);
            transition(s.list.Get(), output, D3D12_RESOURCE_STATE_COPY_SOURCE,
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
    } else {
        temporal.dlss_evaluate = nullptr;
        temporal.dlss_quality = DlssQuality::Off;
        temporal.fsr_quality = Fsr1Quality::Off;
        s.report.dlss_active = false;
        s.report.fsr_temporal_active = false;
        runtime_log_error(label, error);
    }
    for (auto *image : inputs)
        transition(s.list.Get(), image, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (evaluated && temporal.resolve_pipeline) {
        resolve_reconstructed_world(s, world, jitter);
        s.report.dlss_active = !use_fsr;
        s.report.fsr_temporal_active = use_fsr;
    }
}

bool record_temporal_inputs(Dx12GeState &s, const CloudCameraCandidate &camera,
                            const std::array<float, 2> &jitter) {
    auto &temporal = s.temporal;
    auto *world = find_framebuffer_target(s, camera.target);
    if (!world || !world->depth_srv_index || world->last_render_epoch != s.frame_epoch ||
        !world->logical_width || !world->logical_height) return false;
    const auto world_to_clip = ge_temporal_world_to_clip(camera.view, camera.projection,
        camera.viewport, camera.depth_viewport, world->logical_width, world->logical_height);
    GeTemporalMatrix clip_to_world;
    if (!ge_temporal_inverse(world_to_clip, clip_to_world)) {
        temporal.epoch = 0;
        return false;
    }
    const std::array<float, 3> forward{camera.view[2], camera.view[5], camera.view[8]};
    float camera_distance_squared = 0.0f;
    float forward_dot = 0.0f;
    for (unsigned axis = 0; axis < 3; ++axis) {
        const float delta = camera.camera_position[axis] - temporal.previous_position[axis];
        camera_distance_squared += delta * delta;
        forward_dot += forward[axis] * temporal.previous_forward[axis];
    }
    // A teleport or a snap to a different view invalidates the temporal history.
    const bool camera_cut = camera_distance_squared > 2500.0f || forward_dot < 0.5f;
    const bool reset = temporal.epoch == 0 || s.frame_epoch - temporal.epoch > 2 || camera_cut ||
        temporal.logical_width != world->logical_width || temporal.logical_height != world->logical_height;
    temporal.probe_reset = reset;
    struct Reprojection {
        GeTemporalMatrix previous_from_current;
        std::array<float, 2> jitter;
        std::uint32_t reset;
    } reprojection{ge_temporal_multiply(temporal.previous_world_to_clip, clip_to_world),
                    jitter, reset ? 1u : 0u};
    temporal.previous_world_to_clip = world_to_clip;
    temporal.previous_position = camera.camera_position;
    temporal.previous_forward = forward;
    temporal.logical_width = world->logical_width;
    temporal.logical_height = world->logical_height;
    temporal.epoch = s.frame_epoch;

    ++temporal.scene_frames;
    const bool readback = temporal.probe && (temporal.scene_frames == 1 || temporal.scene_frames % 30 == 0);
    s.list->OMSetRenderTargets(0u, nullptr, FALSE, nullptr);
    transition(s.list.Get(), world->depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
               D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    CloudRenderTarget *outputs[]{&temporal.motion, &temporal.depth};
    D3D12_CPU_DESCRIPTOR_HANDLE views[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        auto &target = *outputs[i];
        views[i] = rtv_cpu(s, target.rtv_index);
        transition(s.list.Get(), target.image.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    s.list->OMSetRenderTargets(2u, views, FALSE, nullptr);
    s.list->SetGraphicsRootSignature(s.root_signature.Get());
    ID3D12DescriptorHeap *heaps[]{s.srv_heap.Get(), s.sampler_heap.Get()};
    s.list->SetDescriptorHeaps(2u, heaps);
    s.list->SetGraphicsRootDescriptorTable(0u, srv_gpu(s, world->depth_srv_index));
    s.list->SetGraphicsRoot32BitConstants(3u, sizeof(reprojection) / sizeof(std::uint32_t), &reprojection, 0u);
    s.list->SetPipelineState(temporal.pipeline.Get());
    set_present_viewport(s, {0, 0, static_cast<int>(s.target_width), static_cast<int>(s.target_height)});
    s.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s.list->DrawInstanced(3u, 1u, 0u, 0u);
    s.list->OMSetRenderTargets(0u, nullptr, FALSE, nullptr);
    transition(s.list.Get(), world->depth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
               D3D12_RESOURCE_STATE_DEPTH_WRITE);
    for (unsigned i = 0; i < 2; ++i) {
        auto *image = outputs[i]->image.Get();
        auto resource_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (readback) {
            transition(s.list.Get(), image, resource_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            resource_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
            D3D12_TEXTURE_COPY_LOCATION src{image, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            D3D12_TEXTURE_COPY_LOCATION dst{temporal.probe.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            dst.PlacedFootprint = temporal.footprint[i];
            s.list->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        transition(s.list.Get(), image, resource_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    evaluate_upscaler(s, *world, camera, jitter, reset, readback);
    if (s.xefg.requested || s.dlss_fg.requested) {
        auto &fg = s.xefg;
        fg.scene_upscaled = temporal.composed_world.last_render_epoch == s.frame_epoch;
        if (!fg.scene_upscaled && fg.scene_color.image &&
            fg.scene_color.width == world->width && fg.scene_color.height == world->height) {
            resolve_target_for_sampling(s, *world, false);
            transition(s.list.Get(), world->color.Get(), world->color_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(s.list.Get(), fg.scene_color.image.Get(), fg.scene_color.state,
                       D3D12_RESOURCE_STATE_COPY_DEST);
            s.list->CopyResource(fg.scene_color.image.Get(), world->color.Get());
            transition(s.list.Get(), world->color.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, world->color_state);
            transition(s.list.Get(), fg.scene_color.image.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                       D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            fg.scene_color.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
        fg.world_epoch = world->last_render_epoch;
        fg.reset_world = reset;
        fg.camera = camera;
        fg.world_jitter = jitter;
    }
    return readback;
}

void log_temporal_probe(Dx12GeState &s, UINT64 fence_value) {
    const auto &temporal = s.temporal;
    std::string error;
    if (!wait_for_fence(s, fence_value, error)) {
        runtime_log_error("dx12 temporal probe", error);
        return;
    }
    void *mapped = nullptr;
    const D3D12_RANGE read{0u, static_cast<SIZE_T>(temporal.probe_bytes)};
    if (FAILED(temporal.probe->Map(0u, &read, &mapped)) || !mapped) return;
    const auto *base = static_cast<const std::byte *>(mapped);
    unsigned covered = 0, moving = 0, invalid = 0;
    for (unsigned y = 0; y < s.target_height; ++y) {
        const auto *motion = reinterpret_cast<const std::uint16_t *>(base +
            temporal.footprint[0].Offset + y * temporal.footprint[0].Footprint.RowPitch);
        const auto *depth = reinterpret_cast<const float *>(base +
            temporal.footprint[1].Offset + y * temporal.footprint[1].Footprint.RowPitch);
        for (unsigned x = 0; x < s.target_width; ++x) {
            if (!std::isfinite(depth[x]) || depth[x] < 0.0f || depth[x] > 1.0f ||
                (motion[2 * x] & 0x7c00u) == 0x7c00u || (motion[2 * x + 1] & 0x7c00u) == 0x7c00u)
                ++invalid;
            if (depth[x] > 0.0f) ++covered;
            if (((motion[2 * x] | motion[2 * x + 1]) & 0x7fffu) != 0u) ++moving;
        }
    }
    const D3D12_RANGE no_write{0u, 0u};
    temporal.probe->Unmap(0u, &no_write);
    runtime_log_line("dx12 temporal frame=" + std::to_string(temporal.scene_frames) +
        " depth_pixels=" + std::to_string(covered) + " motion_pixels=" + std::to_string(moving) +
        " invalid_pixels=" + std::to_string(invalid) +
        " reset=" + std::to_string(temporal.probe_reset));

    if (temporal.upscale_probe && (temporal.reconstructing() || temporal.dlss_evaluate)) {
        const D3D12_RANGE output_read{0u, static_cast<SIZE_T>(temporal.upscale_probe_bytes)};
        if (SUCCEEDED(temporal.upscale_probe->Map(0u, &output_read, &mapped)) && mapped) {
            const auto *pixels = static_cast<const std::uint8_t *>(mapped);
            unsigned nonblack = 0u;
            for (unsigned y = 0; y < temporal.upscale_output_height; ++y) {
                const auto *row = pixels + temporal.upscale_footprint.Offset +
                    y * temporal.upscale_footprint.Footprint.RowPitch;
                for (unsigned x = 0; x < temporal.upscale_output_width; ++x)
                    if (row[x * 4u] || row[x * 4u + 1u] || row[x * 4u + 2u]) ++nonblack;
            }
            temporal.upscale_probe->Unmap(0u, &no_write);
            runtime_log_line(std::string("dx12 ") + temporal.upscaler_name() + " readback frame=" +
                std::to_string(temporal.upscale_frames) +
                " colored_pixels=" + std::to_string(nonblack));
        }
    }
}

bool scene_copy_crop(const Dx12GeState &s, const Dx12Batch &batch, const Dx12FramebufferTarget &target,
                     std::array<float, 4> &crop) {
    if (!batch.draw.through || !batch.framebuffer_feedback || batch.feedback_address != kVcsWorldFramebuffer ||
        batch.draw.texture_width != kVcsWorldCanvasSize || batch.draw.texture_height != kVcsWorldCanvasSize ||
        batch.draw.clear_mode || batch.first_vertex >= s.vertices.size() ||
        batch.vertex_count > s.vertices.size() - batch.first_vertex ||
        !target.logical_width || !target.logical_height) return false;
    const auto &origin = s.vertices[batch.first_vertex];
    float du = 0.0f, dv = 0.0f;
    for (const auto &vertex : std::span(s.vertices).subspan(batch.first_vertex, batch.vertex_count)) {
        if (std::abs(vertex.x - origin.x) > 1.0f) du = (vertex.u - origin.u) / (vertex.x - origin.x);
        if (std::abs(vertex.y - origin.y) > 1.0f) dv = (vertex.v - origin.v) / (vertex.y - origin.y);
    }
    crop = {origin.u - origin.x * du, origin.v - origin.y * dv,
            target.logical_width * du, target.logical_height * dv};
    return std::isfinite(crop[0]) && std::isfinite(crop[1]) &&
           crop[2] >= 0.25f && crop[2] <= 1.05f && crop[3] >= 0.25f && crop[3] <= 1.05f;
}

bool record_xefg_inputs(Dx12GeState &s, const Dx12Batch &batch, const Dx12FramebufferTarget &target,
                         Dx12FramebufferTarget *current_target) {
    auto &fg = s.xefg;
    if ((!fg.proxy_active && !s.dlss_fg.requested) || fg.composite_ready || !fg.world_epoch ||
        fg.world_epoch == fg.last_tagged_world || fg.world_epoch != s.temporal.epoch ||
        s.frame_epoch - fg.world_epoch > 2u ||
        !s.temporal.resolve_root || !fg.inputs_pipeline || !fg.color_pipeline) return false;
    std::array<float, 4> crop{};
    if (!scene_copy_crop(s, batch, target, crop)) return false;

    const auto region = calculate_presentation_rectangle(
        s.swap_width, s.swap_height, target.width, target.height,
        vcs_configuration().display.aspect_mode, vcs_configuration().display.integer_scale);
    const auto *world_target = find_framebuffer_target(s, kVcsWorldFramebuffer);
    const float world_w = static_cast<float>(std::max<UINT>(1u, world_target ? world_target->width : s.target_width));
    const float world_h = static_cast<float>(std::max<UINT>(1u, world_target ? world_target->height : s.target_height));
    const float scale_u = world_w / static_cast<float>(std::max<UINT>(1u, s.target_width));
    const float scale_v = world_h / static_cast<float>(std::max<UINT>(1u, s.target_height));
    const std::array<float, 4> active_crop{
        crop[0] * scale_u, crop[1] * scale_v, crop[2] * scale_u, crop[3] * scale_v};
    const UINT active_max_w = fg.scene_upscaled
        ? s.composition_width
        : std::max<UINT>(1u, static_cast<UINT>(world_w) * kReferenceWidth / kVcsWorldCanvasSize);
    const UINT active_max_h = fg.scene_upscaled
        ? s.composition_height
        : std::max<UINT>(1u, static_cast<UINT>(world_h) * kReferenceHeight / kVcsWorldCanvasSize);
    const UINT input_width = std::min(static_cast<UINT>(std::max(1, region.width)), active_max_w);
    const UINT input_height = std::min(static_cast<UINT>(std::max(1, region.height)), active_max_h);
    std::string error;
    if (!ensure_scene_texture(s, fg.motion, DXGI_FORMAT_R16G16_FLOAT, input_width, input_height, error) ||
        !ensure_scene_texture(s, fg.depth, DXGI_FORMAT_R32_FLOAT, input_width, input_height, error) ||
        !ensure_scene_texture(s, fg.color, kColorFormat, s.swap_width, s.swap_height, error)) {
        runtime_log_error("dx12 XeSS-FG inputs", error);
        return false;
    }

    if (current_target) resolve_target_for_sampling(s, *current_target, false);
    s.list->OMSetRenderTargets(0u, nullptr, FALSE, nullptr);
    s.list->SetGraphicsRootSignature(s.temporal.resolve_root.Get());
    ID3D12DescriptorHeap *heaps[]{s.srv_heap.Get()};
    s.list->SetDescriptorHeaps(1u, heaps);
    const auto color_srv = fg.scene_upscaled ? s.temporal.upscale_output_srv : fg.scene_color.srv_index;
    s.list->SetGraphicsRootDescriptorTable(0u, srv_gpu(s, color_srv));
    s.list->SetGraphicsRootDescriptorTable(1u, srv_gpu(s, s.temporal.depth.srv_index));
    s.list->SetGraphicsRootDescriptorTable(2u, srv_gpu(s, s.temporal.motion.srv_index));
    const float mapping[]{active_crop[0], active_crop[1], active_crop[2], active_crop[3],
                          input_width / (s.target_width * std::max(0.001f, active_crop[2])),
                          input_height / (s.target_height * std::max(0.001f, active_crop[3]))};
    s.list->SetGraphicsRoot32BitConstants(3u, 6u, mapping, 0u);
    s.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    const auto start_render = [&](CloudRenderTarget &image) {
        transition(s.list.Get(), image.image.Get(), image.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        image.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        return rtv_cpu(s, image.rtv_index);
    };
    const D3D12_CPU_DESCRIPTOR_HANDLE inputs[]{start_render(fg.motion), start_render(fg.depth)};
    s.list->OMSetRenderTargets(2u, inputs, FALSE, nullptr);
    set_present_viewport(s, {0, 0, static_cast<int>(input_width), static_cast<int>(input_height)});
    s.list->SetPipelineState(fg.inputs_pipeline.Get());
    s.list->DrawInstanced(3u, 1u, 0u, 0u);

    if (fg.scene_upscaled)
        transition(s.list.Get(), s.temporal.upscale_output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (!fg.scene_upscaled) {
        const float color_mapping[]{crop[0], crop[1], crop[2], crop[3], mapping[4], mapping[5]};
        s.list->SetGraphicsRoot32BitConstants(3u, 6u, color_mapping, 0u);
    }
    const auto color = start_render(fg.color);
    s.list->OMSetRenderTargets(1u, &color, FALSE, nullptr);
    constexpr float black[]{0.0f, 0.0f, 0.0f, 1.0f};
    s.list->ClearRenderTargetView(color, black, 0u, nullptr);
    set_present_viewport(s, region);
    s.list->SetPipelineState(fg.color_pipeline.Get());
    s.list->DrawInstanced(3u, 1u, 0u, 0u);
    s.list->OMSetRenderTargets(0u, nullptr, FALSE, nullptr);
    if (fg.scene_upscaled)
        transition(s.list.Get(), s.temporal.upscale_output.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    for (auto *image : {&fg.motion, &fg.depth, &fg.color}) {
        transition(s.list.Get(), image->image.Get(), image->state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        image->state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    fg.region = region;
    // Convert GE clip coordinates to the visible D3D clip space for XeSS-FG.
    constexpr std::array<float, 12> identity{1,0,0, 0,1,0, 0,0,1, 0,0,0};
    const auto projection = ge_temporal_world_to_clip(identity, fg.camera.projection, fg.camera.viewport,
        fg.camera.depth_viewport, s.temporal.logical_width, s.temporal.logical_height);
    const GeTemporalMatrix viewport{1.0f / crop[2],0,0,0, 0,-1.0f / crop[3],0,0,
        0,0,1,0, (1.0f - 2.0f * crop[0]) / crop[2] - 1.0f,
        1.0f - (1.0f - 2.0f * crop[1]) / crop[3],0,1};
    fg.input_projection = ge_temporal_multiply(viewport, projection);
    fg.input_view = ge_temporal_view_matrix(fg.camera.view);
    fg.input_jitter = {
        std::clamp(fg.world_jitter[0] * mapping[4], -0.5f, 0.5f),
        std::clamp(fg.world_jitter[1] * mapping[5], -0.5f, 0.5f)
    };
    fg.input_world = fg.world_epoch;
    fg.reset_inputs = fg.reset_world;
    fg.composite_ready = true;
    return true;
}

bool tag_xefg_present(Dx12GeState &s) {
    auto &fg = s.xefg;
    if (!fg.proxy_active || !fg.composite_ready || !s.swapchain) return false;
    Dx12XeFgFrame frame{fg.color.image.Get(), fg.depth.image.Get(), fg.motion.image.Get(),
        s.backbuffers[s.swapchain->GetCurrentBackBufferIndex()].Get(),
        static_cast<unsigned>(fg.region.x), static_cast<unsigned>(fg.region.y),
        static_cast<unsigned>(fg.region.width), static_cast<unsigned>(fg.region.height)};
    // A column-vector GE matrix has the same memory layout as the equivalent
    // row-vector DirectX matrix stored in row-major order.
    std::copy(fg.input_view.begin(), fg.input_view.end(), frame.view);
    std::copy(fg.input_projection.begin(), fg.input_projection.end(), frame.projection);
    frame.jitter_x = fg.input_jitter[0];
    frame.jitter_y = fg.input_jitter[1];
    if (fg.last_present != std::chrono::steady_clock::time_point{})
        frame.render_time_ms =
            std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - fg.last_present).count();
    frame.reset = fg.reset_inputs || fg.last_tagged_world == 0 || fg.input_world - fg.last_tagged_world > 2u;
    if (!fg.tag(fg.context, s.list.Get(), &frame)) return false;
    fg.last_tagged_world = fg.input_world;
    return true;
}

bool record_direct_present(Dx12GeState &s, Dx12FramebufferTarget &source,
                           std::string &error) noexcept {
    if (!ensure_swapchain(s, error)) return false;
    PresentationRectangle rect = calculate_presentation_rectangle(
        s.swap_width, s.swap_height, source.width, source.height,
        vcs_configuration().display.aspect_mode, vcs_configuration().display.integer_scale);
    rect.width = std::max(1, rect.width);
    rect.height = std::max(1, rect.height);
    const bool upscale = !s.fsr_target_failed && s.fsr_easu_pipeline && s.fsr_rcas_pipeline &&
        static_cast<UINT>(rect.width) >= source.width &&
        static_cast<UINT>(rect.height) >= source.height &&
        (static_cast<UINT>(rect.width) > source.width ||
         static_cast<UINT>(rect.height) > source.height);
    const bool fsr_ready = upscale && ensure_fsr_easu_target(s, rect.width, rect.height, error);
    if (upscale && !fsr_ready) {
        runtime_log_error("dx12 FSR 1", error);
        error.clear();
        s.fsr_target_failed = true;
    }
    const bool dlss_fg_render = s.dlss_fg.requested && s.dlss_fg.context &&
        ensure_dlss_fg_targets(s, error);
    const UINT index = s.swapchain->GetCurrentBackBufferIndex();
    ID3D12Resource *backbuffer = dlss_fg_render ? s.dlss_fg.real_backbuffer.Get()
                                                : s.backbuffers[index].Get();
    resolve_target_for_sampling(s, source, false);
    transition(s.list.Get(), backbuffer,
               dlss_fg_render ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_PRESENT,
               D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv = dlss_fg_render ? rtv_cpu(s, s.dlss_fg.real_rtv_index)
                                                           : swap_rtv(s, index);
    s.list->OMSetRenderTargets(1u, &rtv, FALSE, nullptr);
    constexpr float black[4]{0.0f, 0.0f, 0.0f, 1.0f};
    s.list->ClearRenderTargetView(rtv, black, 0u, nullptr);
    s.list->SetGraphicsRootSignature(s.root_signature.Get());
    ID3D12DescriptorHeap *heaps[]{s.srv_heap.Get(), s.sampler_heap.Get()};
    s.list->SetDescriptorHeaps(2u, heaps);
    s.list->SetGraphicsRootDescriptorTable(0u, srv_gpu(s, source.srv_index));
    const bool fxaa = vcs_configuration().rendering.smaa && !s.xefg.proxy_active &&
        !s.temporal.reconstructing();
    s.list->SetGraphicsRootDescriptorTable(
        1u, sampler_gpu(s, fsr_ready || fxaa ? cloud_linear_sampler(s) : present_sampler(s)));
    s.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    if (fsr_ready) {
        auto &target = s.fsr_easu_target;
        const auto fsr_rtv = rtv_cpu(s, target.rtv_index);
        const UINT dimensions[]{target.width, target.height};
        transition(s.list.Get(), target.image.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                   D3D12_RESOURCE_STATE_RENDER_TARGET);
        s.list->OMSetRenderTargets(1u, &fsr_rtv, FALSE, nullptr);
        set_present_viewport(s, {0, 0, rect.width, rect.height});
        s.list->SetPipelineState(s.fsr_easu_pipeline.Get());
        s.list->SetGraphicsRoot32BitConstants(3u, 2u, dimensions, 0u);
        s.list->DrawInstanced(3u, 1u, 0u, 0u);
        transition(s.list.Get(), target.image.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        s.list->OMSetRenderTargets(1u, &rtv, FALSE, nullptr);
        s.list->SetGraphicsRootDescriptorTable(0u, srv_gpu(s, target.srv_index));
        s.list->SetPipelineState(s.fsr_rcas_pipeline.Get());
    } else {
        s.list->SetPipelineState(s.present_pipeline.Get());
        s.list->SetGraphicsRoot32BitConstant(3u, fxaa ? 1u : 0u, 0u);
    }
    set_present_viewport(s, rect);
    s.list->DrawInstanced(3u, 1u, 0u, 0u);
    transition(s.list.Get(), backbuffer, D3D12_RESOURCE_STATE_RENDER_TARGET,
               dlss_fg_render ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_PRESENT);
    // Keep persistent framebuffer targets shader-readable between display
    // intervals. The next render pass transitions only the target it writes.
    return true;
}

Dx12Texture *find_cached_texture(Dx12GeState &s, std::uint64_t key) noexcept {
    if (s.last_texture_lookup != nullptr && s.last_texture_lookup_key == key)
        return s.last_texture_lookup;
    const auto found = s.textures.find(key);
    if (found == s.textures.end()) {
        s.last_texture_lookup = nullptr;
        s.last_texture_lookup_key = key;
        return nullptr;
    }
    s.last_texture_lookup_key = key;
    s.last_texture_lookup = &found->second;
    return s.last_texture_lookup;
}

void clear_texture_lookup_cache(Dx12GeState &s) noexcept {
    s.last_texture_lookup = nullptr;
    s.last_texture_lookup_key = 0u;
}

void unlink_replacement(Dx12GeState &s, std::uint64_t id, std::uint64_t key) {
    if (id == 0u) return;
    const auto entry = s.replacement_keys.find(id);
    if (entry != s.replacement_keys.end() && entry->second == key)
        s.replacement_keys.erase(entry);
}

D3D12_RESOURCE_DESC texture_desc(UINT width, UINT height, UINT levels) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1u;
    desc.MipLevels = static_cast<UINT16>(levels);
    desc.Format = kColorFormat;
    desc.SampleDesc.Count = 1u;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    return desc;
}

bool create_placed_texture(Dx12GeState &s, D3D12_RESOURCE_DESC desc, Dx12Texture &texture,
                           std::size_t page_limit = kMaxTextureHeapPages) {
    if (!s.texture_heap_pool_enabled || s.texture_heap_reuse_blocked) return false;
    // Only small top mips qualify for 4 KiB placement. Use standard alignment
    // for HD chains and let the driver size the entire resource before packing.
    desc.Alignment = desc.Width <= 128u && desc.Height <= 128u
        ? D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    const auto allocation = s.device->GetResourceAllocationInfo(0u, 1u, &desc);
    if (allocation.SizeInBytes == 0u || allocation.SizeInBytes > kTextureHeapPageSize / 2u ||
        allocation.Alignment != desc.Alignment) return false;

    const auto offset_for = [&](UINT64 cursor) {
        return ((cursor + allocation.Alignment - 1u) / allocation.Alignment) * allocation.Alignment;
    };
    const std::shared_ptr<Dx12TextureHeapPage> *selected = nullptr;
    UINT64 offset = 0u;
    for (const auto &page : s.texture_heap_pages) {
        // Cache entries and in-flight frame slots own every used range.
        if (page.use_count() == 1 && page->cursor != 0u) {
            page->cursor = 0u;
            ++s.texture_heap_resets;
        }
        const auto candidate = offset_for(page->cursor);
        if (candidate <= kTextureHeapPageSize - allocation.SizeInBytes) {
            selected = &page;
            offset = candidate;
            break;
        }
    }
    const bool needs_page = selected == nullptr;
    if (needs_page) {
        const auto budget = static_cast<UINT64>(vcs_configuration().rendering.texture_cache_mb) * 1024ull * 1024ull;
        // Pages now also serve HD textures. Grow lazily, leaving room for
        // oversized committed images and the other processes on this GPU.
        if (s.texture_heap_pages.size() >= std::min(page_limit, s.texture_heap_page_limit) ||
            (s.texture_heap_pages.size() + 1u) * kTextureHeapPageSize > budget * 3u / 4u) return false;
        DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
        if (query_local_video_memory(s, memory) &&
            memory.CurrentUsage + kHdVramHeadroom + kTextureHeapPageSize > memory.Budget) return false;
        D3D12_HEAP_DESC heap{};
        heap.SizeInBytes = kTextureHeapPageSize;
        heap.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.Properties.CreationNodeMask = 1u;
        heap.Properties.VisibleNodeMask = 1u;
        heap.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        heap.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
        try {
            auto page = std::make_shared<Dx12TextureHeapPage>();
            if (FAILED(s.device->CreateHeap(&heap, IID_PPV_ARGS(&page->heap)))) return false;
            s.texture_heap_pages.push_back(std::move(page));
        } catch (const std::bad_alloc &) {
            return false;
        }
        selected = &s.texture_heap_pages.back();
    }
    const auto &page = *selected;
    if (FAILED(s.device->CreatePlacedResource(page->heap.Get(), offset, &desc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture.image)))) {
        if (needs_page) s.texture_heap_pages.pop_back();
        return false;
    }
    texture.heap_page = page;
    page->cursor = offset + allocation.SizeInBytes;
    ++s.placed_texture_creates;
    return true;
}

void warm_texture_reserve(Dx12GeState &s) {
    const auto &config = vcs_configuration().rendering;
    const auto *setting = std::getenv("PSPRECOMP_DX12_TEXTURE_RESERVE");
    if (!s.texture_heap_pool_enabled || !config.performance_tuning ||
        (setting && std::strcmp(setting, "0") == 0)) return;
    DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
    if (!query_local_video_memory(s, memory) || memory.CurrentUsage >= memory.Budget) return;
    const auto available_mb = (memory.Budget - memory.CurrentUsage) / (1024u * 1024u);
    const auto pages = dx12_reserve_pages(config.texture_cache_mb, config.texture_cache_entries,
                                           s.texture_heap_page_limit, available_mb);
    if (!pages) return;

    // Keep the small shapes on tighter budgets. No committed fallback here.
    const auto start = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < dx12_reserve_shapes.size(); ++i) {
        const auto shape = dx12_reserve_shapes[i];
        if (shape.side >= 512u && pages < 32u) continue;
        const auto count = pages == dx12_city_reserve_pages ? shape.city_count : shape.count;
        auto &bucket = s.texture_reserve[i];
        try { bucket.reserve(count); }
        catch (const std::bad_alloc &) { break; }
        const auto desc = texture_desc(shape.side, shape.side, shape.levels);
        while (bucket.size() < count) {
            Dx12Texture empty{};
            if (!create_placed_texture(s, desc, empty, pages)) break;
            bucket.push_back({std::move(empty.heap_page), std::move(empty.image)});
        }
    }
    if (Dx12PerfScope::timing_enabled()) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start).count();
        write_frame_diagnostic("[dx12-texture-reserve] images=%llu pages=%zu time_us=%lld\n",
            static_cast<unsigned long long>(s.placed_texture_creates), s.texture_heap_pages.size(),
            static_cast<long long>(us));
    }
}

bool take_reserved_texture(Dx12GeState &s, Dx12Texture &texture) {
    const auto i = dx12_reserve_index(texture.width, texture.height, texture.mip_levels);
    if (i == s.texture_reserve.size() || s.texture_heap_reuse_blocked) return false;
    auto &bucket = s.texture_reserve[i];
    if (bucket.empty()) return false;
    // No previous submissions reference this resource. Its first upload,
    // descriptor lifetime and eventual retirement follow the normal path.
    texture.image = std::move(bucket.back().resource);
    texture.heap_page = std::move(bucket.back().heap_page);
    bucket.pop_back();
    ++s.texture_reserve_hits;
    return true;
}

bool prepare_texture_upload(Dx12GeState &s, const GeGpuDrawDescriptor &draw,
                            std::uint32_t base_width, std::uint32_t base_height,
                            std::uint32_t mip_levels, std::vector<std::byte> owned,
                            TextureReplacement replacement = {}) noexcept {
    const auto packed = replacement ? replacement.pixels : std::span<const std::byte>(owned);
    const auto largest_dimension = std::max(base_width, base_height);
    // The GE exposes eight PSP levels. A replacement PNG can generate a
    // longer chain because its dimensions are those of the native GPU image.
    if (!s.enabled || !draw.texture_enabled || base_width == 0u || base_height == 0u ||
        largest_dimension > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        mip_levels == 0u || mip_levels > D3D12_REQ_MIP_LEVELS ||
        mip_levels > std::bit_width(largest_dimension)) return false;
    std::size_t expected = 0u;
    std::uint32_t w = base_width, h = base_height;
    for (std::uint32_t level = 0u; level < mip_levels; ++level) {
        const std::uint64_t bytes = static_cast<std::uint64_t>(w) * h * 4ull;
        if (bytes > std::numeric_limits<std::size_t>::max() - expected) return false;
        expected += static_cast<std::size_t>(bytes);
        w = std::max(1u, w >> 1u);
        h = std::max(1u, h >> 1u);
    }
    if (packed.size() != expected) return false;
    const std::uint64_t key = texture_key(draw);
    // Hash every mip, including alpha. A streaming burst may submit dozens
    // of chains in one frame, so avoid a serial multiply per byte.
    const std::uint64_t checksum = XXH3_64bits(packed.data(), packed.size());
    const auto found = s.textures.find(key);
    if (found != s.textures.end()) {
        auto &texture = found->second;
        if (texture.checksum == checksum && texture.width == base_width &&
            texture.height == base_height && texture.mip_levels == mip_levels) {
            unlink_replacement(s, texture.descriptor.texture_replacement_id, key);
            texture.descriptor = draw;
            texture.signature_epoch = texture.last_used_epoch = s.frame_epoch;
            texture.pending_replacement = texture.replacement_retry_epoch = 0u;
            if (draw.texture_replacement_id)
                s.replacement_keys[draw.texture_replacement_id] = key;
            ++s.report.texture_cache_hits;
            return true;
        }
    }
    const auto retire = [&](auto cached) {
        // In-flight frames can still reference the old texture and descriptor.
        for (auto &frame : s.frames)
            frame.transient_resources.push_back({cached->second.heap_page, cached->second.image});
        retire_texture_srv(s, cached->second.srv_index);
        s.texture_cache_bytes -= cached->second.byte_size;
        clear_texture_lookup_cache(s);
        unlink_replacement(s, cached->second.descriptor.texture_replacement_id, cached->first);
        s.textures.erase(cached);
    };
    const std::uint32_t entry_limit = vcs_configuration().rendering.texture_cache_entries;
    const std::uint64_t byte_limit = static_cast<std::uint64_t>(vcs_configuration().rendering.texture_cache_mb) * 1024ull * 1024ull;
    const bool replacing = found != s.textures.end();
    const auto old_bytes = replacing ? found->second.byte_size : 0u;
    while (s.textures.size() - static_cast<std::size_t>(replacing) >= entry_limit ||
           s.texture_cache_bytes - old_bytes + packed.size() > byte_limit) {
        auto victim = s.textures.end();
        for (auto it = s.textures.begin(); it != s.textures.end(); ++it) {
            if (it == found || it->second.last_used_epoch == s.frame_epoch) continue;
            if (victim == s.textures.end() ||
                it->second.last_used_epoch < victim->second.last_used_epoch)
                victim = it;
        }
        if (victim == s.textures.end()) {
            ++s.report.rejected_texture_decodes;
            return false;
        }
        retire(victim);
        ++s.report.evicted_textures;
    }

    const auto desc = texture_desc(base_width, base_height, mip_levels);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    Dx12Texture texture{};
    texture.descriptor = draw;
    texture.width = base_width;
    texture.height = base_height;
    texture.mip_levels = mip_levels;
    texture.checksum = checksum;
    texture.signature_epoch = s.frame_epoch;
    texture.last_used_epoch = s.frame_epoch;
    texture.byte_size = expected;
    texture.rgba8 = std::move(owned);
    texture.replacement = std::move(replacement);
    HRESULT hr = S_OK;
    {
        Dx12PerfScope timing(s.report.perf_texture_resource_calls, s.report.perf_texture_resource_ns);
        if (!take_reserved_texture(s, texture) && !create_placed_texture(s, desc, texture))
            hr = s.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   IID_PPV_ARGS(&texture.image));
    }
    if (FAILED(hr)) { runtime_log_error("dx12 texture create", hr_text(hr, "CreateCommittedResource(texture)")); return false; }

    // Stage 45.2 defers the CPU copy until the frame slot is fence-safe.
    // The texture owns or pins the mip chain, so allocating/mapping a D3D12
    // upload resource here is pure churn. record_pending_texture_uploads() copies
    // it into the persistent mapped arena of the frame being submitted.
    texture.srv_index = allocate_texture_srv(s);
    if (texture.srv_index == 0u) {
        ++s.report.rejected_texture_decodes;
        runtime_log_error("dx12 texture", "SRV descriptor heap exhausted");
        return false;
    }
    texture.sampler_index = ensure_sampler(s, draw);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Format = kColorFormat;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = mip_levels;
    s.device->CreateShaderResourceView(texture.image.Get(), &srv, srv_cpu(s, texture.srv_index));
    static const bool capture_last_texture = std::getenv("PSPRECOMP_CAPTURE_LAST_TEXTURE") != nullptr;
    if (capture_last_texture) {
        const auto base_bytes = static_cast<std::size_t>(base_width) * base_height * 4u;
        const auto base = texture.pixels().first(base_bytes);
        s.last_texture_rgba.assign(base.begin(), base.end());
    }
    const std::uint32_t srv_index = texture.srv_index;
    // Keep the PSP image until the HD resource and its descriptor are usable.
    if (replacing) retire(found);
    s.texture_cache_bytes += texture.byte_size;
    s.pending_texture_keys.push_back(key);
    s.textures.emplace(key, std::move(texture));
    if (draw.texture_replacement_id)
        s.replacement_keys[draw.texture_replacement_id] = key;
    ++s.report.decoded_texture_uploads;
    static const bool census = std::getenv("PSPRECOMP_DX12_TEXTURE_CENSUS") != nullptr;
    if (census) write_frame_diagnostic(
        "[texture-shape] epoch=%llu width=%u height=%u levels=%u replacement=%u\n",
        static_cast<unsigned long long>(s.frame_epoch), base_width, base_height, mip_levels,
        draw.texture_replacement_id ? 1u : 0u);
    s.report.decoded_texture_bytes += expected;
    s.report.texture_images_created = s.textures.size();
    s.report.texture_image_uploads = s.report.decoded_texture_uploads;
    s.report.texture_image_upload_bytes += expected;
    s.report.last_texture_key = key;
    s.report.last_texture_checksum = checksum;
    s.report.last_texture_width = base_width;
    s.report.last_texture_height = base_height;
    s.report.last_texture_format = draw.texture_format;
    if (draw.texture_format == 4u) ++s.report.decoded_t4_textures;
    if (draw.texture_format == 5u) ++s.report.decoded_t8_textures;
    if (draw.texture_format <= 2u) ++s.report.decoded_direct16_textures;
    if (draw.texture_format == 3u) ++s.report.decoded_direct32_textures;
    if (draw.texture_format == 6u) ++s.report.decoded_indexed16_textures;
    if (draw.texture_format == 7u) ++s.report.decoded_indexed32_textures;
    if (draw.texture_format == 8u) ++s.report.decoded_dxt1_textures;
    if (draw.texture_format == 9u) ++s.report.decoded_dxt3_textures;
    if (draw.texture_format == 10u) ++s.report.decoded_dxt5_textures;
    if (draw.texture_format >= 8u && draw.texture_format <= 10u)
        s.report.compressed_texture_formats_active = true;
    s.report.uploaded_mip_levels += mip_levels;
    s.report.texture_descriptor_layout_created = true;
    s.report.texture_descriptor_pool_created = true;
    s.report.texture_descriptor_sets_allocated = s.textures.size();
    (void)srv_index;
    return true;
}

void record_pending_texture_uploads(Dx12GeState &s, Dx12FrameResources &frame) noexcept {
    constexpr UINT64 kPlacementAlignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    const auto align_up = [](UINT64 value, UINT64 alignment) noexcept {
        return (value + alignment - 1u) & ~(alignment - 1u);
    };

    for (const std::uint64_t key : s.pending_texture_keys) {
        auto found = s.textures.find(key);
        if (found == s.textures.end()) continue;
        Dx12Texture &texture = found->second;
        if (!texture.image || texture.pixels().empty() || texture.upload_recorded) continue;

        const D3D12_RESOURCE_DESC desc = texture.image->GetDesc();
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, D3D12_REQ_MIP_LEVELS> footprints{};
        std::array<UINT, D3D12_REQ_MIP_LEVELS> rows{};
        std::array<UINT64, D3D12_REQ_MIP_LEVELS> row_sizes{};
        UINT64 upload_bytes = 0u;
        s.device->GetCopyableFootprints(&desc, 0u, texture.mip_levels, 0u,
                                         footprints.data(), rows.data(), row_sizes.data(),
                                         &upload_bytes);

        const UINT64 arena_offset = align_up(
            static_cast<UINT64>(frame.texture_upload_cursor), kPlacementAlignment);
        const bool use_arena = s.texture_upload_ring_enabled &&
            frame.texture_upload_buffer && frame.mapped_texture_upload &&
            arena_offset <= kTextureUploadCapacity &&
            upload_bytes <= kTextureUploadCapacity - arena_offset;

        ID3D12Resource *upload_resource = nullptr;
        std::byte *mapped_base = nullptr;
        UINT64 footprint_base = 0u;
        ComPtr<ID3D12Resource> fallback_upload;

        if (use_arena) {
            footprint_base = arena_offset;
            s.device->GetCopyableFootprints(&desc, 0u, texture.mip_levels, footprint_base,
                                             footprints.data(), rows.data(), row_sizes.data(),
                                             nullptr);
            upload_resource = frame.texture_upload_buffer.Get();
            mapped_base = frame.mapped_texture_upload;
            frame.texture_upload_cursor = static_cast<std::size_t>(footprint_base + upload_bytes);
        } else {
            // Extremely large streaming bursts keep the old safe behavior rather
            // than dropping a texture. This path should be rare; the normal path
            // performs zero upload-resource allocations per texture.
            D3D12_RESOURCE_DESC upload{};
            upload.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            upload.Width = std::max<UINT64>(upload_bytes, 256u);
            upload.Height = 1u;
            upload.DepthOrArraySize = 1u;
            upload.MipLevels = 1u;
            upload.Format = DXGI_FORMAT_UNKNOWN;
            upload.SampleDesc.Count = 1u;
            upload.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12_HEAP_PROPERTIES up_heap{};
            up_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
            const HRESULT create_hr = s.device->CreateCommittedResource(
                &up_heap, D3D12_HEAP_FLAG_NONE, &upload,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                IID_PPV_ARGS(&fallback_upload));
            if (FAILED(create_hr)) {
                runtime_log_error("dx12 texture upload",
                    hr_text(create_hr, "CreateCommittedResource(texture upload fallback)"));
                continue;
            }
            void *mapped = nullptr;
            const D3D12_RANGE no_read{0u, 0u};
            const HRESULT map_hr = fallback_upload->Map(0u, &no_read, &mapped);
            if (FAILED(map_hr) || mapped == nullptr) {
                runtime_log_error("dx12 texture upload",
                    hr_text(map_hr, "Map(texture upload fallback)"));
                continue;
            }
            upload_resource = fallback_upload.Get();
            mapped_base = static_cast<std::byte *>(mapped);
        }

        std::size_t source_offset = 0u;
        std::uint32_t w = texture.width;
        std::uint32_t h = texture.height;
        for (std::uint32_t level = 0u; level < texture.mip_levels; ++level) {
            const std::size_t row_bytes = static_cast<std::size_t>(w) * 4u;
            for (std::uint32_t y = 0u; y < h; ++y) {
                std::memcpy(mapped_base + footprints[level].Offset +
                                static_cast<std::size_t>(y) * footprints[level].Footprint.RowPitch,
                            texture.pixels().data() + source_offset +
                                static_cast<std::size_t>(y) * row_bytes,
                            row_bytes);
            }
            source_offset += row_bytes * h;
            w = std::max(1u, w >> 1u);
            h = std::max(1u, h >> 1u);
        }

        if (fallback_upload) {
            fallback_upload->Unmap(0u, nullptr);
            frame.transient_resources.push_back({{}, fallback_upload});
        }

        if (texture.heap_page) {
            D3D12_RESOURCE_BARRIER activate{};
            activate.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
            activate.Aliasing.pResourceAfter = texture.image.Get();
            s.list->ResourceBarrier(1u, &activate);
        }
        for (std::uint32_t level = 0u; level < texture.mip_levels; ++level) {
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = texture.image.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = level;
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = upload_resource;
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = footprints[level];
            s.list->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        }
        transition(s.list.Get(), texture.image.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        texture.upload_recorded = true;
    }
}

void finish_texture_uploads(Dx12GeState &s, bool submitted) noexcept {
    std::erase_if(s.pending_texture_keys, [&](std::uint64_t key) {
        const auto found = s.textures.find(key);
        if (found == s.textures.end()) return true;
        auto &texture = found->second;
        if (std::exchange(texture.upload_recorded, false) && submitted) {
            // The frame-owned staging resource keeps the bytes alive until its fence.
            texture.pending_upload.Reset();
            std::vector<std::byte>().swap(texture.rgba8);
            texture.replacement = {};
        }
        return texture.pixels().empty();
    });
}

GeGpuVertex screen_to_d3d(GeGpuVertex source) noexcept {
    float w = source.w;
    if (!std::isfinite(w) || std::fabs(w) < 1.0e-12f) w = 1.0f;
    source.x = (source.x * (2.0f / static_cast<float>(kReferenceWidth)) - 1.0f) * w;
    // D3D's viewport has +Y upward in NDC while the PSP/Vulkan path used -1 at
    // the top edge. Negate the Vulkan-space Y mapping here.
    source.y = (1.0f - source.y * (2.0f / static_cast<float>(kReferenceHeight))) * w;
    source.z = std::clamp(source.z / 65535.0f, 0.0f, 1.0f) * w;
    source.w = w;
    source.transform_control = 0u;
    return source;
}

float dot4(const std::array<float, 16> &m, std::size_t row,
           float x, float y, float z, float w) noexcept {
    return m[row] * x + m[4u + row] * y + m[8u + row] * z + m[12u + row] * w;
}

Dx12TransformConstants make_transform_constants(const Dx12Batch &batch,
                                                 std::uint32_t logical_width,
                                                 std::uint32_t logical_height,
                                                 const std::array<float, 2> &jitter_ndc) noexcept {
    Dx12TransformConstants constants{};
    logical_width = std::max<std::uint32_t>(1u, logical_width);
    logical_height = std::max<std::uint32_t>(1u, logical_height);
    if (!batch.hardware_transform) {
        // Mode 2 converts already viewport-transformed PSP screen coordinates
        // into D3D clip space using this framebuffer's *logical* extent.
        constants.uv = {2.0f / static_cast<float>(logical_width),
                        2.0f / static_cast<float>(logical_height),
                        1.0f / 65535.0f, 0.0f};
        constants.row0[0] = jitter_ndc[0];
        constants.row0[1] = jitter_ndc[1];
        constants.control = {2u, 0u, 0u, 0u};
        return constants;
    }
    const GeGpuHardwareTransform &hw = batch.transform;
    const auto row = [&](std::size_t r) {
        return std::array<float, 4>{
            hw.model_to_clip[r], hw.model_to_clip[4u + r],
            hw.model_to_clip[8u + r], hw.model_to_clip[12u + r]};
    };
    const auto add_scaled = [](const std::array<float, 4> &a, float sa,
                               const std::array<float, 4> &b, float sb) {
        return std::array<float, 4>{a[0] * sa + b[0] * sb,
                                    a[1] * sa + b[1] * sb,
                                    a[2] * sa + b[2] * sb,
                                    a[3] * sa + b[3] * sb};
    };
    const auto clip_x = row(0u);
    const auto clip_y = row(1u);
    const auto clip_z = row(2u);
    const auto clip_w = row(3u);
    const float x_a = hw.viewport_scale_x * (2.0f / static_cast<float>(logical_width));
    const float x_b = (hw.viewport_center_x - hw.viewport_offset_x) *
                      (2.0f / static_cast<float>(logical_width)) - 1.0f;
    const float y_a = hw.viewport_scale_y * (2.0f / static_cast<float>(logical_height));
    const float y_b = (hw.viewport_center_y - hw.viewport_offset_y) *
                      (2.0f / static_cast<float>(logical_height)) - 1.0f;
    constexpr float inv_depth = 1.0f / 65535.0f;
    const float z_a = hw.viewport_scale_z * inv_depth;
    const float z_b = hw.viewport_center_z * inv_depth;
    constants.row0 = add_scaled(clip_x, x_a, clip_w, x_b + jitter_ndc[0]);
    constants.row1 = add_scaled(clip_y, -y_a, clip_w, -y_b - jitter_ndc[1]);
    constants.row2 = add_scaled(clip_z, z_a, clip_w, z_b);
    constants.row3 = clip_w;
    constants.view_z = hw.model_to_view_z;
    constants.uv = {hw.uv_scale_u, hw.uv_scale_v, hw.uv_offset_u, hw.uv_offset_v};
    constants.fog = {hw.fog_end, hw.fog_slope, 0.0f, 0.0f};
    constants.control = {1u, hw.depth_clip_enabled ? 1u : 0u,
                         hw.vertex_color_affine ? 1u : 0u, 0u};
    constants.color_mul = hw.vertex_color_mul;
    constants.color_add = hw.vertex_color_add;
    return constants;
}

GeGpuVertex model_to_d3d(GeGpuVertex source, const GeGpuHardwareTransform &t) noexcept {
    const float x = source.x, y = source.y, z = source.z, w = source.w;
    const float cx = dot4(t.model_to_clip, 0u, x, y, z, w);
    const float cy = dot4(t.model_to_clip, 1u, x, y, z, w);
    float cz = dot4(t.model_to_clip, 2u, x, y, z, w);
    float cw = dot4(t.model_to_clip, 3u, x, y, z, w);
    if (!std::isfinite(cw) || std::fabs(cw) < 1.0e-12f) cw = 1.0f;
    const float x_a = t.viewport_scale_x * (2.0f / static_cast<float>(kReferenceWidth));
    const float x_b = (t.viewport_center_x - t.viewport_offset_x) *
                      (2.0f / static_cast<float>(kReferenceWidth)) - 1.0f;
    const float y_a = t.viewport_scale_y * (2.0f / static_cast<float>(kReferenceHeight));
    const float y_b = (t.viewport_center_y - t.viewport_offset_y) *
                      (2.0f / static_cast<float>(kReferenceHeight)) - 1.0f;
    constexpr float inv_depth = 1.0f / 65535.0f;
    const float z_a = t.viewport_scale_z * inv_depth;
    const float z_b = t.viewport_center_z * inv_depth;
    source.x = cx * x_a + cw * x_b;
    source.y = -(cy * y_a + cw * y_b);
    source.z = cz * z_a + cw * z_b;
    source.w = cw;
    if (!t.depth_clip_enabled)
        source.z = std::clamp(source.z, 0.0f, cw);
    const float view_z = t.model_to_view_z[0] * x + t.model_to_view_z[1] * y +
                         t.model_to_view_z[2] * z + t.model_to_view_z[3] * w;
    source.fog_factor = std::clamp((view_z + t.fog_end) * t.fog_slope, 0.0f, 1.0f);
    source.u = source.u * t.uv_scale_u + t.uv_offset_u;
    source.v = source.v * t.uv_scale_v + t.uv_offset_v;
    source.transform_control = 0u;
    return source;
}

void clear_accumulation(Dx12GeState &s) noexcept {
    s.hd_upload_bytes = 0u;
    s.hd_upload_count = 0u;
    s.vertices.clear();
    s.packed_0115_vertices.clear();
    s.raw_model_vertices.clear();
    s.raw_model_states.clear();
    s.raw_model_draw_count = 0u;
    s.indices.clear();
    s.batches.clear();
    s.cloud_cameras.clear();
}

bool create_backend(Dx12GeState &s, std::string &error) noexcept {
    const auto &config = vcs_configuration();
    s.raw_model_enabled = raw_model_requested();
    const char *temporal_probe = std::getenv("PSPRECOMP_DX12_TEMPORAL_PROBE");
    const char *dlss_probe = std::getenv("PSPRECOMP_DX12_DLSS_PROBE");
    const bool probe_dlss = dlss_probe && *dlss_probe == '1';
    s.temporal.diagnostic = probe_dlss || (temporal_probe && *temporal_probe == '1');
    HRESULT hr = CreateDXGIFactory2(0u, IID_PPV_ARGS(&s.factory));
    if (FAILED(hr)) { error = hr_text(hr, "CreateDXGIFactory2(DX12 GE)"); return false; }
    if (!select_adapter(s, error)) return false;
    hr = D3D12CreateDevice(s.adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&s.device));
    if (FAILED(hr)) { error = hr_text(hr, "D3D12CreateDevice(DX12 GE)"); return false; }

    auto &temporal = s.temporal;
    s.report.dlss_available = load_dx12_dlss(s);
    if (s.report.dlss_available) temporal.dlss_quality = config.rendering.dlss;
    s.report.fsr_temporal_available = temporal.fsr.load(s.device.Get());
    if (temporal.dlss_quality == DlssQuality::Off && s.report.fsr_temporal_available)
        temporal.fsr_quality = config.rendering.fsr_temporal;
    if (temporal.fsr_quality == Fsr1Quality::Off &&
        (probe_dlss || temporal.dlss_quality != DlssQuality::Off) && !initialize_dx12_dlss(s, error)) {
        runtime_log_error("dx12 DLSS", error);
        error.clear();
        temporal.dlss_quality = DlssQuality::Off;
        s.report.dlss_available = false;
    }
    s.xefg.available = load_dx12_xefg(s);
    s.report.frame_generation_available = s.dlss_fg.supported || s.xefg.available;
    const bool fg_wanted = s.report.frame_generation_available && config.rendering.frame_generation &&
        config.rendering.fsr1 == Fsr1Quality::Off;
    InternalResolutionDimensions internal{}, dims{};
    compute_dx12_render_dimensions(s, config, internal, dims);
    if (temporal.fsr_quality != Fsr1Quality::Off) {
        if (temporal.fsr.initialize(s.device.Get(), s.target_width, s.target_height,
            temporal.upscale_output_width, temporal.upscale_output_height, error)) {
            runtime_log_line(std::string("dx12 FSR provider: ") + temporal.fsr.version());
        } else {
            runtime_log_error("dx12 FSR temporal", error);
            error.clear();
            temporal.fsr_quality = Fsr1Quality::Off;
            s.report.fsr_temporal_available = false;
            compute_dx12_render_dimensions(s, config, internal, dims);
        }
    }
    temporal.enabled = temporal.diagnostic || temporal.reconstructing() || fg_wanted;
    const char *readback = std::getenv("PSPRECOMP_DX12_GE_READBACK");
    s.use_window_copy = config.rendering.dx12_window_copy && !config.rendering.frame_generation &&
        !config.rendering.smaa && config.rendering.fsr1 == Fsr1Quality::Off;
    s.readback_enabled = s.use_window_copy || (readback != nullptr && *readback != '\0' && *readback != '0');
    s.asynchronous_window_copy = s.use_window_copy;
    if (const char *copy = std::getenv("PSPRECOMP_DX12_ASYNC_WINDOW_COPY"))
        s.asynchronous_window_copy = s.use_window_copy || std::strcmp(copy, "1") == 0;
    if (const char *present = std::getenv("PSPRECOMP_DX12_NONBLOCKING_PRESENT"))
        s.nonblocking_present = std::strcmp(present, "1") == 0;
    if (const char *ring = std::getenv("PSPRECOMP_DX12_TEXTURE_UPLOAD_RING");
        ring != nullptr && *ring != '\0') {
        s.texture_upload_ring_enabled = *ring != '0' &&
            std::strcmp(ring, "false") != 0 && std::strcmp(ring, "FALSE") != 0 &&
            std::strcmp(ring, "off") != 0 && std::strcmp(ring, "OFF") != 0;
    } else {
        s.texture_upload_ring_enabled = true;
    }
    const char *texture_heap_pool = std::getenv("PSPRECOMP_DX12_TEXTURE_HEAP_POOL");
    s.texture_heap_pool_enabled = !texture_heap_pool || std::strcmp(texture_heap_pool, "1") == 0;
    const char *texture_heap_pages = std::getenv("PSPRECOMP_DX12_TEXTURE_HEAP_PAGES");
    s.texture_heap_page_limit = texture_heap_pages == nullptr ? kMaxTextureHeapPages
        : (std::strcmp(texture_heap_pages, "48") == 0 ? 48u : 32u);
    select_depth_and_msaa(s);
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = s.device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&s.queue));
    if (FAILED(hr)) { error = hr_text(hr, "CreateCommandQueue(DX12 GE)"); return false; }

    D3D12_HEAP_PROPERTIES upload_heap{};
    upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC upload{};
    upload.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    upload.Width = kGeometryUploadCapacity;
    upload.Height = 1u;
    upload.DepthOrArraySize = 1u;
    upload.MipLevels = 1u;
    upload.Format = DXGI_FORMAT_UNKNOWN;
    upload.SampleDesc.Count = 1u;
    upload.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for (Dx12FrameResources &frame : s.frames) {
        hr = s.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frame.allocator));
        if (FAILED(hr)) { error = hr_text(hr, "CreateCommandAllocator(DX12 GE frame)"); return false; }
        hr = s.device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &upload,
                                                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                IID_PPV_ARGS(&frame.upload_buffer));
        if (FAILED(hr)) { error = hr_text(hr, "CreateCommittedResource(DX12 GE geometry upload)"); return false; }
        void *mapped = nullptr;
        const D3D12_RANGE no_read{0u, 0u};
        hr = frame.upload_buffer->Map(0u, &no_read, &mapped);
        if (FAILED(hr) || mapped == nullptr) { error = hr_text(hr, "Map(DX12 GE geometry upload)"); return false; }
        frame.mapped_upload = static_cast<std::byte *>(mapped);

        if (s.texture_upload_ring_enabled) {
            D3D12_RESOURCE_DESC texture_upload = upload;
            texture_upload.Width = kTextureUploadCapacity;
            hr = s.device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &texture_upload,
                                                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                    IID_PPV_ARGS(&frame.texture_upload_buffer));
            if (FAILED(hr)) { error = hr_text(hr, "CreateCommittedResource(DX12 texture upload arena)"); return false; }
            mapped = nullptr;
            hr = frame.texture_upload_buffer->Map(0u, &no_read, &mapped);
            if (FAILED(hr) || mapped == nullptr) { error = hr_text(hr, "Map(DX12 texture upload arena)"); return false; }
            frame.mapped_texture_upload = static_cast<std::byte *>(mapped);
        }
        frame.texture_upload_cursor = 0u;
        frame.transient_resources.reserve(128u);
    }
    hr = s.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, s.frames[0].allocator.Get(), nullptr,
                                     IID_PPV_ARGS(&s.list));
    if (FAILED(hr)) { error = hr_text(hr, "CreateCommandList(DX12 GE)"); return false; }
    s.list->Close();

    hr = s.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.texture_allocator));
    if (FAILED(hr)) { error = hr_text(hr, "CreateCommandAllocator(DX12 GE texture)"); return false; }
    hr = s.device->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, s.texture_allocator.Get(), nullptr,
                                     IID_PPV_ARGS(&s.texture_list));
    if (FAILED(hr)) { error = hr_text(hr, "CreateCommandList(DX12 GE texture)"); return false; }
    s.texture_list->Close();

    hr = s.device->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s.fence));
    if (FAILED(hr)) { error = hr_text(hr, "CreateFence(DX12 GE)"); return false; }
    s.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (s.fence_event == nullptr) { error = "CreateEventW failed for DX12 GE fence"; return false; }
    if (!compile_shaders(s, error)) return false;
    if (!create_root_signature(s, error)) return false;
    if (!create_cloud_root_signature(s, error)) return false;
    if (!create_targets(s, error)) return false;
    if (!ensure_cloud_targets(s, error)) return false;
    if (!create_present_pipeline(s, error)) return false;
    if (s.temporal.pipeline && !create_temporal_targets(s, error)) return false;
    if (temporal.pipeline && (temporal.reconstructing() || (temporal.diagnostic && temporal.dlss_context)) &&
        !create_upscale_targets(s, error)) return false;
    if (!configure_frame_generation(s, fg_wanted, error)) return false;
    if (!create_cloud_target_pipeline(s, error)) return false;
    if (!create_cloud_resolve_pipeline(s, error)) return false;
    if (!create_cloud_composite_pipeline(s, error)) return false;
    s.vertices.reserve(262144u);
    s.packed_0115_vertices.reserve(2621440u);
    s.indices.reserve(524288u);
    s.batches.reserve(4096u);
    // Stage 45.2: reserve hot node maps up front. City streaming otherwise can
    // grow buckets while the GE thread is preparing a frame. References to
    // unordered_map nodes remain valid across rehash, but avoiding rehash also
    // reduces allocator/driver-thread noise.
    s.textures.reserve(std::max<std::uint32_t>(256u,
        vcs_configuration().rendering.texture_cache_entries));
    s.frame_targets.reserve(64u);
    s.pipelines.reserve(512u);
    s.sampler_cache.reserve(64u);
    s.pending_texture_keys.reserve(256u);
    s.free_texture_srvs.reserve(1024u);
    s.retired_texture_srvs.reserve(256u);
    warm_texture_reserve(s);
    if (Dx12PerfScope::timing_enabled() && !initialize_gpu_execution_timing(s, upload))
        std::fprintf(stderr, "[gpu-execution] unavailable\n");
    return true;
}

bool destroy_backend(Dx12GeState &s, bool process_exiting = false) noexcept {
    const bool trace = s.enabled && std::getenv("PSPRECOMP_SHUTDOWN_DIAG");
    std::string drain_error;
    const bool drained = !s.queue || !s.fence || wait_for_gpu(s, drain_error);
    if (!drained) {
        runtime_log_error("dx12 ge shutdown", drain_error);
        if (!process_exiting && s.device && SUCCEEDED(s.device->GetDeviceRemovedReason())) {
            stop_backend_submissions(s);
            return false;
        }
    } else {
        if (trace) std::fprintf(stderr, "[shutdown] dx12-queue-drained\n");
        for (UINT slot = 0u; slot < kFrameCount; ++slot)
            log_completed_gpu_execution(s, s.frames[(s.frame_cursor + slot) % kFrameCount]);
    }
    for (Dx12FrameResources &frame : s.frames) {
        if (frame.upload_buffer && frame.mapped_upload != nullptr)
            frame.upload_buffer->Unmap(0u, nullptr);
        if (frame.texture_upload_buffer && frame.mapped_texture_upload != nullptr)
            frame.texture_upload_buffer->Unmap(0u, nullptr);
        frame.mapped_upload = nullptr;
        frame.mapped_texture_upload = nullptr;
        frame.transient_resources.clear();
        frame.texture_upload_buffer.Reset();
        frame.upload_buffer.Reset();
        frame.texture_upload_cursor = 0u;
        frame.allocator.Reset();
        frame.fence_value = 0u;
        frame.gpu_timestamp_queries.Reset();
        frame.gpu_timestamp_readback.Reset();
        frame.gpu_timestamp_pending = false;
    }
    s.gpu_timestamp_frequency = 0u;
    release_swapchain_buffers(s);
    s.swapchain.Reset();
    if (trace) std::fprintf(stderr, "[shutdown] dx12-swapchain-released\n");
    close_xefg_context(s.xefg);
    if (s.xefg.module) FreeLibrary(s.xefg.module);
    s.xefg = {};
    s.swap_rtv_heap.Reset();
    s.present_pipeline.Reset();
    s.fsr_easu_pipeline.Reset();
    s.fsr_rcas_pipeline.Reset();
    s.fsr_easu_target = {};
    // Tear down features and parameters, but let Windows close the NGX core
    // with the process. Live renderer resets still fully shut down NGX.
    const bool defer_ngx = process_exiting &&
        ((s.temporal.dlss_context && s.temporal.dlss_close_process) ||
         (s.dlss_fg.context && s.dlss_fg.close_process));
    if (s.dlss_fg.context) {
        if (defer_ngx && s.dlss_fg.close_process) s.dlss_fg.close_process(s.dlss_fg.context);
        else if (s.dlss_fg.shutdown) s.dlss_fg.shutdown(s.dlss_fg.context);
    }
    s.dlss_fg = {};
    if (defer_ngx && s.temporal.dlss_context && s.temporal.dlss_close_process)
        s.temporal.dlss_close_process(s.temporal.dlss_context);
    else if (s.temporal.dlss_context) s.temporal.dlss_shutdown(s.temporal.dlss_context);
    if (trace) std::fprintf(stderr, "[shutdown] dx12-dlss-released\n");
    if (s.temporal.dlss_module && !defer_ngx) FreeLibrary(s.temporal.dlss_module);
    s.temporal = {};
    s.fsr_target_failed = false;
    s.cloud_target_pipeline.Reset();
    s.cloud_resolve_pipeline.Reset();
    s.cloud_composite_pipeline.Reset();
    s.cloud_target_pixel_shader.Reset();
    s.cloud_resolve_pixel_shader.Reset();
    s.cloud_composite_pixel_shader.Reset();
    s.cloud_history = {};
    s.cloud_march = {};
    s.cloud_resolve_srv_base = {};
    s.cloud_history_index = 0u;
    s.cloud_temporal_frame = 0u;
    s.cloud_previous_camera = {};
    s.cloud_previous_ray_basis = {};
    s.cloud_history_valid = false;
    s.present_pixel_shader.Reset();
    s.present_vertex_shader.Reset();
    s.pipelines.clear();
    clear_texture_lookup_cache(s);
    s.textures.clear();
    for (auto &bucket : s.texture_reserve) bucket.clear();
    s.texture_reserve_hits = 0u;
    s.texture_heap_pages.clear();
    s.placed_texture_creates = 0u;
    s.texture_heap_resets = 0u;
    s.texture_heap_pool_enabled = false;
    s.texture_heap_reuse_blocked = false;
    s.replacement_keys.clear();
    s.pending_texture_keys.clear();
    s.free_texture_srvs.clear();
    s.retired_texture_srvs.clear();
    s.sampler_cache.clear();
    s.known_frame_targets.clear();
    s.last_registered_framebuffer_target = 0xFFFFFFFFu;
    s.pixel_shader.Reset();
    s.packed_0115_vertex_shader.Reset();
    s.vertex_shader.Reset();
    s.root_signature.Reset();
    s.cloud_root_signature.Reset();
    unmap_published_readback(s);
    s.published_readback_buffer.Reset();
    s.published_readback_capacity = 0u;
    s.readback_buffer.Reset();
    s.readback_capacity = 0u;
    s.pending_readback_fence = 0u;
    s.busy_readback_intervals = 0u;
    s.frame_targets.clear();
    s.sampler_heap.Reset();
    s.srv_heap.Reset();
    s.dsv_heap.Reset();
    s.rtv_heap.Reset();
    s.texture_list.Reset();
    s.texture_allocator.Reset();
    s.list.Reset();
    if (s.fence_event != nullptr) CloseHandle(s.fence_event);
    s.fence_event = nullptr;
    s.fence.Reset();
    s.queue.Reset();
    s.device.Reset();
    s.adapter.Reset();
    s.factory.Reset();
    s.frame_rgba.clear();
    s.last_texture_rgba.clear();
    s.texture_cache_bytes = 0u;
    s.hd_vram_remaining = UINT64_MAX;
    s.hd_next_budget_query = 0u;
    s.async_hd_textures = false;
    s.next_rtv = 0u;
    s.next_dsv = 0u;
    s.next_srv = 1u;
    s.next_sampler = 1u;
    s.frame_cursor = 0u;
    s.frame_epoch = 1u;
    s.sample_count = 1u;
    s.sample_quality = 0u;
    s.depth_format = kDepthFormat;
    s.depth_bits = 32u;
    s.swap_width = s.swap_height = 0u;
    s.native_window = nullptr;
    s.direct_present_ok = false;
    s.presented_framebuffer = 0u;
    s.missed_display_intervals = 0u;
    s.swapchain_tearing = false;
    clear_accumulation(s);
    s.enabled = false;
    return true;
}

} // namespace

bool initialize_ge_gpu_backend(std::string &error) {
    Dx12GeState &s = state();
    if (!destroy_backend(s)) {
        error = "DX12 queue did not complete before renderer reinitialization";
        return false;
    }
    s.report = {};
    s.display_framebuffer = 0u;
    const RenderingConfiguration &rendering = vcs_configuration().rendering;
    s.report.requested = rendering.backend == RenderingBackend::DirectX12
        ? GeGpuBackendKind::DirectX12 : GeGpuBackendKind::Software;
    s.report.active = GeGpuBackendKind::Software;
    s.report.frames_in_flight_capacity = kFrameCount;
    if (rendering.backend != RenderingBackend::DirectX12) {
        s.report.message = "Software GE backend active";
        error.clear();
        return true;
    }
    if (!rendering.dx12_ge_color) {
        s.report.message = "DirectX 12 presentation active; native DX12 GE path is available but DX12GEColor=false";
        error.clear();
        return true;
    }
    if (!create_backend(s, error)) {
        const std::string native_error = error;
        runtime_log_error("dx12 ge initialize", native_error);
        if (!destroy_backend(s)) return false;
        const char *strict = std::getenv("PSPRECOMP_DX12_GE_STRICT");
        const bool strict_mode = strict != nullptr && *strict != '\0' && *strict != '0';
        s.report.requested = GeGpuBackendKind::DirectX12;
        s.report.active = GeGpuBackendKind::Software;
        s.report.frames_in_flight_capacity = kFrameCount;
        s.report.message = "Native DirectX 12 GE failed; using stable software GE with DX12 presentation: " + native_error;
        error = native_error;
        return !strict_mode;
    }
    s.enabled = true;
    const char *async_hd = std::getenv("PSPRECOMP_DX12_ASYNC_HD");
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    const auto *preload = std::getenv("PSPRECOMP_DX12_PRELOAD_HD");
    const bool warm_world = (!preload || std::strcmp(preload, "0") != 0) &&
        GlobalMemoryStatusEx(&memory) && memory.ullAvailPhys >= (5ull << 30);
    configure_texture_replacement_async(async_hd == nullptr || std::strcmp(async_hd, "0") != 0, warm_world);
    s.async_hd_textures = texture_replacement_async();
    s.report.active = GeGpuBackendKind::DirectX12;
    s.report.loader_opened = true;
    s.report.instance_created = true;
    s.report.device_created = true;
    s.report.transfer_buffer_created = true;
    s.report.transfer_memory_mapped = true;
    s.report.command_pool_created = true;
    s.report.transfer_self_test_passed = true;
    s.report.offscreen_image_created = true;
    s.report.offscreen_image_memory_bound = true;
    s.report.offscreen_image_view_created = true;
    s.report.render_pass_created = true;
    s.report.framebuffer_created = true;
    s.report.shader_modules_created = true;
    s.report.graphics_pipeline_created = false;
    s.report.offscreen_self_test_passed = true;
    s.report.physical_device_count = 1u;
    s.report.graphics_queue_family = 0u;
    s.report.memory_type_index = 0u;
    s.report.upload_capacity_bytes = kGeometryUploadCapacity;
    s.report.offscreen_width = s.target_width;
    s.report.offscreen_height = s.target_height;
    s.report.game_frame_readback_bytes = s.readback_enabled ? s.frame_rgba.size() : 0u;
    s.report.frames_in_flight_capacity = kFrameCount;
    s.report.texture_descriptor_layout_created = true;
    s.report.texture_descriptor_pool_created = true;
    s.report.textured_shader_modules_created = true;
    s.report.textured_pipeline_created = true;
    s.report.full_mip_chain_active = true;
    s.report.mipmap_state_active = true;
    s.report.base_texture_formats_active = true;
    s.report.depth_image_created = true;
    s.report.depth_image_memory_bound = true;
    s.report.depth_image_view_created = true;
    s.report.depth_attachment_active = true;
    s.report.alpha_test_shader_active = true;
    s.report.standard_alpha_blend_pipeline_active = true;
    s.report.observed_blend_modes_pipeline_active = true;
    s.report.color_write_mask_pipeline_active = true;
    s.report.fog_shader_active = true;
    s.report.message = "DirectX 12 native GE path: packed/lit 0x0115 GPU decode + native strips/indexing + hardware culling + batch merge + PSP textures + widescreen HUD";
    s.report.message += s.use_window_copy ? " + asynchronous Win32 window copy" : " + direct swapchain";
    runtime_log_line(std::string("dx12 ge initialized adapter=") + s.adapter_name +
                     " target=" + std::to_string(s.target_width) + "x" +
                     std::to_string(s.target_height) +
                     " msaa=" + std::to_string(s.sample_count) +
                     " depth=" + std::to_string(s.depth_bits));
    error.clear();
    return true;
}

void shutdown_ge_gpu_backend() noexcept {
    Dx12GeState &s = state();
    if (s.enabled) runtime_log_line("dx12 ge shutdown");
    if (!destroy_backend(s)) return;
    s.report = {};
    s.display_framebuffer = 0u;
}
void shutdown_ge_gpu_backend_for_exit() noexcept { destroy_backend(state(), true); }

bool ge_gpu_backend_active() noexcept { return state().enabled; }
bool ge_gpu_backend_transfer_ready() noexcept { return state().enabled; }
bool ge_gpu_backend_graphics_ready() noexcept { return state().enabled; }

void ge_gpu_backend_record_draw(const GeGpuDrawDescriptor &draw) noexcept {
    Dx12GeState &s = state();
    if (!s.enabled) return;
    ++s.report.draw_calls;
    s.report.vertices += draw.vertex_count;
    if (draw.texture_enabled) ++s.report.textured_draw_calls;
    const std::uint32_t target = draw.framebuffer_address & 0x001FFFF0u;
    // Register/create render targets as soon as the GE identifies them. That
    // makes a target produced by an earlier PRIM immediately available as a
    // GPU SRV to a later framebuffer-feedback PRIM in the same display interval.
    if (draw.framebuffer_stride != 0u || target == s.display_framebuffer) {
        // VCS emits long runs into the same framebuffer. Stage 44.6 performed
        // an unordered_set insert + unordered_map lookup + resource ensure for
        // every PRIM. Cache the hot target and touch the containers only when
        // the target actually changes (or has not been created yet).
        if (target != s.last_registered_framebuffer_target ||
            find_framebuffer_target(s, target) == nullptr) {
            s.last_registered_framebuffer_target = target;
            s.known_frame_targets.insert(target);
            s.report.framebuffer_targets_observed = s.known_frame_targets.size();
            std::string error;
            if (!ensure_framebuffer_target(s, target, error) && !error.empty())
                runtime_log_error("dx12 framebuffer target", error);
        }
        const std::uint32_t logical_width = target == s.display_framebuffer
            ? kReferenceWidth
            : std::max<std::uint32_t>(1u, draw.framebuffer_stride != 0u
                  ? draw.framebuffer_stride
                  : static_cast<std::uint32_t>(std::max(1, draw.scissor_x1 + 1)));
        const std::uint32_t logical_height = target == s.display_framebuffer
            ? kReferenceHeight
            : static_cast<std::uint32_t>(std::max(1, draw.scissor_y1 + 1));
        note_framebuffer_logical_extent(s, target, logical_width, logical_height);
    }
    // When a later composition pass samples a render target, the texture state
    // provides the authoritative logical texture extent. This is available
    // before command recording, so all earlier accumulated vertices can still
    // be mapped into the correct coordinate space at finish_color_frame().
    if (draw.texture_enabled) {
        const std::uint32_t feedback = draw.texture_address & 0x001FFFF0u;
        if (Dx12FramebufferTarget *feedback_target = find_feedback_target(s, draw.texture_address)) {
            if (feedback == s.display_framebuffer) {
                feedback_target->logical_width = kReferenceWidth;
                feedback_target->logical_height = kReferenceHeight;
            } else {
                // Texture state is authoritative once the render target is used
                // as a texture. Framebuffer stride is allocation pitch, not
                // necessarily visible width (the display itself is 480 wide
                // with a 512-pixel stride).
                const std::uint32_t texture_width = draw.texture_width != 0u
                    ? draw.texture_width : draw.texture_buffer_width;
                if (texture_width != 0u) feedback_target->logical_width = texture_width;
                if (draw.texture_height != 0u) feedback_target->logical_height = draw.texture_height;
            }
        }
    }
}

void ge_gpu_backend_observe_camera(const std::array<float, 12> &view,
                                   const std::array<float, 16> &projection,
                                   const std::array<float, 6> &viewport,
                                   const std::array<float, 3> &camera_position,
                                   const GeGpuDrawDescriptor &draw,
                                   std::uint32_t vertex_weight,
                                   const std::array<float, 2> &depth_viewport) noexcept {
    Dx12GeState &s = state();
    if (!s.enabled || (!s.temporal.enabled && !vcs_configuration().volumetric_clouds.enabled) ||
        vertex_weight == 0u || !draw.depth_test_enabled) return;
    if (!std::all_of(view.begin(), view.end(), [](float value) { return std::isfinite(value); }) ||
        !std::all_of(projection.begin(), projection.end(), [](float value) { return std::isfinite(value); }) ||
        !std::all_of(viewport.begin(), viewport.end(), [](float value) { return std::isfinite(value); }) ||
        !std::all_of(camera_position.begin(), camera_position.end(),
                     [](float value) { return std::isfinite(value); }))
        return;
    const std::uint32_t target = draw.framebuffer_address & 0x001FFFF0u;
    const auto found = std::find_if(
        s.cloud_cameras.begin(), s.cloud_cameras.end(),
        [&](const CloudCameraCandidate &candidate) {
            return candidate.target == target && candidate.view == view &&
                   candidate.projection == projection && candidate.viewport == viewport &&
                   candidate.depth_viewport == depth_viewport;
        });
    if (found != s.cloud_cameras.end()) {
        found->weight += vertex_weight;
        found->camera_position = camera_position;
        if ((draw.depth_function & 7u) >= 2u) found->occluding_weight += vertex_weight;
        return;
    }
    // Normal gameplay has only a handful of camera variants per frame. A hard
    // cap prevents malformed guest state from growing this host-only observer.
    if (s.cloud_cameras.size() >= 16u) return;
    const std::uint64_t occluding_weight = (draw.depth_function & 7u) >= 2u
        ? vertex_weight : 0u;
    s.cloud_cameras.push_back({view, projection, viewport, camera_position,
                               target, vertex_weight, occluding_weight, depth_viewport});
}

bool ge_gpu_backend_stage_vertices(const GeGpuDrawDescriptor &, std::span<const GeGpuVertex> vertices) noexcept {
    Dx12GeState &s = state();
    if (!s.enabled) return false;
    ++s.report.staged_draw_calls;
    s.report.staged_vertices += vertices.size();
    s.report.staged_bytes += vertices.size_bytes();
    return true;
}

bool ge_gpu_backend_texture_needed(const GeGpuDrawDescriptor &draw) noexcept {
    Dx12GeState &s = state();
    if (!s.enabled || !draw.texture_enabled || draw.texture_format > 10u ||
        draw.texture_width == 0u || draw.texture_height == 0u) return false;
    if (find_feedback_target(s, draw.texture_address) != nullptr) {
        ++s.report.texture_cache_hits;
        return false; // native GPU->GPU framebuffer feedback: no CPU decode
    }
    ++s.report.texture_decode_requests;
    const std::uint64_t key = texture_key(draw);
    Dx12Texture *found = find_cached_texture(s, key);
    if (found == nullptr) return true;
    found->signature_epoch = s.frame_epoch;
    found->last_used_epoch = s.frame_epoch;
    if (draw.texture_content_signature != 0u &&
        found->descriptor.texture_content_signature != draw.texture_content_signature)
        return true;
    if (found->replacement_retry_epoch != 0u && found->replacement_retry_epoch <= s.frame_epoch &&
        s.hd_upload_count < kHdImagesPerFrame && s.hd_upload_bytes < kHdUploadPerFrame &&
        (s.hd_upload_count == 0u ||
         std::chrono::steady_clock::now() - s.hd_first_promotion < kHdPromotionWindow)) {
        found->replacement_retry_epoch = 0;
        return true;
    }
    ++s.report.texture_cache_hits;
    return false;
}

void ge_gpu_backend_prepare_texture_keys(GeGpuDrawDescriptor &draw) noexcept {
    if (!draw.texture_enabled) {
        draw.texture_cache_key_hint = 0u;
        draw.texture_image_key_hint = 0u;
        return;
    }
    draw.texture_cache_key_hint = 0u;
    draw.texture_image_key_hint = 0u;
    const std::uint64_t key = texture_key(draw);
    draw.texture_cache_key_hint = key;
    draw.texture_image_key_hint = key;
}

bool ge_gpu_backend_texture_signature_needed(const GeGpuDrawDescriptor &draw) noexcept {
    Dx12GeState &s = state();
    if (!s.enabled || !draw.texture_enabled || draw.texture_width == 0u || draw.texture_height == 0u)
        return false;
    if (find_feedback_target(s, draw.texture_address) != nullptr)
        return false; // framebuffer target already has authoritative content on the GPU
    Dx12Texture *found = find_cached_texture(s, texture_key(draw));
    return found == nullptr || found->signature_epoch != s.frame_epoch;
}

bool ge_gpu_backend_is_framebuffer_feedback_texture(const GeGpuDrawDescriptor &draw) noexcept {
    auto &s = state();
    return s.enabled && draw.texture_enabled &&
           find_feedback_target(s, draw.texture_address) != nullptr;
}
GeGpuWidescreenHud ge_gpu_backend_widescreen_hud(
    const GeGpuDrawDescriptor &draw) noexcept {
    GeGpuWidescreenHud hud{};
    Dx12GeState &s = state();
    if (!s.enabled) return hud;

    const VcsConfiguration &config = vcs_configuration();
    if (!config.initialized || !config.widescreen.enabled) return hud;

    // Widescreen is a property of the output surface, not of the internal
    // resolution. Keeping these independent allows a 960x544 performance
    // target to still produce a correct 21:9/32:9 camera and HUD.
    const DisplaySurfaceDimensions output =
        resolve_display_surface_dimensions(config.display);
    const float shrink = widescreen_stretch_factor(config, output.width, output.height);
    if (!std::isfinite(shrink) || shrink <= 0.0f ||
        std::abs(shrink - 1.0f) < 1.0e-5f)
        return hud;

    // Through-mode HUD vertices use the logical coordinate space of the PSP
    // target. The display target is 480 px wide; oversized offscreen targets
    // scale the same span, so preserve their center while shrinking UI X.
    std::uint32_t logical_width = kReferenceWidth;
    if (const Dx12FramebufferTarget *target =
            find_framebuffer_target(s, draw.framebuffer_address)) {
        logical_width = std::max<std::uint32_t>(1u, target->logical_width);
    }

    hud.shrink = shrink;
    hud.display_scale_x = static_cast<float>(kReferenceWidth) /
                          static_cast<float>(logical_width);
    hud.source_center = static_cast<float>(logical_width) * 0.5f;
    return hud;
}
void ge_gpu_backend_note_through_extent(const GeGpuDrawDescriptor &, float, float) noexcept {}
bool ge_gpu_backend_adopt_shared_texture(const GeGpuDrawDescriptor &draw) noexcept {
    if (!draw.texture_replacement_id) return false;
    auto &s = state();
    const auto entry = s.replacement_keys.find(draw.texture_replacement_id);
    if (entry == s.replacement_keys.end()) return false;
    const auto old = s.textures.find(entry->second);
    if (old == s.textures.end() ||
        old->second.descriptor.texture_replacement_id != draw.texture_replacement_id)
        return false;

    const auto key = texture_key(draw);
    auto *texture = &old->second;
    if (key != entry->second) {
        // Batches and pending uploads still resolve this frame's keys at submit.
        // Older submissions already hold the immutable SRV and sampler on the GPU.
        if (texture->last_used_epoch == s.frame_epoch || !texture->pixels().empty() ||
            s.textures.contains(key)) return false;
        clear_texture_lookup_cache(s);
        auto node = s.textures.extract(old);
        node.key() = key;
        texture = &s.textures.insert(std::move(node)).position->second;
        entry->second = key;
        texture->sampler_index = ensure_sampler(s, draw);
    }
    texture->descriptor = draw;
    texture->signature_epoch = texture->last_used_epoch = s.frame_epoch;
    texture->pending_replacement = texture->replacement_retry_epoch = 0u;
    ++s.report.shared_texture_images;
    ++s.report.texture_cache_hits;
    return true;
}
bool ge_gpu_backend_try_texture_replacement(std::size_t bytes) noexcept {
    auto &s = state();
    if (!s.async_hd_textures) return true;
    const auto now = std::chrono::steady_clock::now();
    if (s.hd_upload_count != 0u && now - s.hd_first_promotion >= kHdPromotionWindow)
        return false;
    if (s.frame_epoch >= s.hd_next_budget_query) {
        s.hd_next_budget_query = s.frame_epoch + 60u;
        DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
        if (query_local_video_memory(s, memory)) {
            s.hd_vram_remaining = memory.Budget > memory.CurrentUsage + kHdVramHeadroom
                ? memory.Budget - memory.CurrentUsage - kHdVramHeadroom : 0u;
        }
    }
    // Permit a large image by itself. Smaller images share the frame budget.
    if (s.hd_upload_count >= kHdImagesPerFrame || bytes > s.hd_vram_remaining ||
        (s.hd_upload_bytes != 0u && s.hd_upload_bytes + bytes > kHdUploadPerFrame))
        return false;
    if (s.hd_upload_count == 0u) s.hd_first_promotion = now;
    s.hd_upload_bytes += bytes;
    ++s.hd_upload_count;
    s.hd_vram_remaining -= bytes;
    return true;
}

std::uint64_t ge_gpu_backend_pending_texture_replacement(const GeGpuDrawDescriptor &draw) noexcept {
    auto &s = state();
    const auto *cached = find_cached_texture(s, texture_key(draw));
    return cached && cached->descriptor.texture_content_signature == draw.texture_content_signature
        ? cached->pending_replacement : 0u;
}

bool ge_gpu_backend_retry_texture_replacement(const GeGpuDrawDescriptor &draw, std::uint64_t id) noexcept {
    auto &s = state();
    auto *cached = find_cached_texture(s, texture_key(draw));
    if (!cached || cached->descriptor.texture_content_signature != draw.texture_content_signature ||
        cached->descriptor.texture_replacement_id != 0u)
        return false;
    cached->pending_replacement = id;
    cached->replacement_retry_epoch = s.frame_epoch + 3u;
    return true;
}

bool ge_gpu_backend_texture_available(const GeGpuDrawDescriptor &draw) noexcept {
    Dx12GeState &s = state();
    if (!s.enabled || !draw.texture_enabled) return false;
    if (const auto *target = find_feedback_target(s, draw.texture_address))
        return target->color != nullptr;
    Dx12Texture *found = find_cached_texture(s, texture_key(draw));
    if (found == nullptr || !found->image) return false;
    found->last_used_epoch = s.frame_epoch;
    return true;
}

bool dx12_upload_replacement(const GeGpuDrawDescriptor &draw, const TextureReplacement &image) noexcept {
    return image && image.owner && prepare_texture_upload(state(), draw, image.width, image.height,
                                                           image.levels, {}, image);
}

bool ge_gpu_backend_upload_decoded_texture(const GeGpuDrawDescriptor &draw, std::uint32_t width,
                                           std::uint32_t height,
                                           std::span<const std::byte> rgba) noexcept {
    if (rgba.empty()) return false;
    std::vector<std::byte> packed(rgba.begin(), rgba.end());
    return prepare_texture_upload(state(), draw, width, height, 1u, std::move(packed));
}

bool ge_gpu_backend_upload_decoded_texture_chain(const GeGpuDrawDescriptor &draw,
                                                 std::span<const GeGpuDecodedMipLevel> levels) noexcept {
    if (levels.empty() || levels.size() > 8u) return false;
    std::size_t total = 0u;
    std::uint32_t w = levels.front().width;
    std::uint32_t h = levels.front().height;
    if (w == 0u || h == 0u) return false;
    for (const auto &level : levels) {
        const std::size_t bytes = static_cast<std::size_t>(level.width) * level.height * 4u;
        if (level.width != w || level.height != h || level.rgba8.size() != bytes) return false;
        total += bytes;
        w = std::max(1u, w >> 1u);
        h = std::max(1u, h >> 1u);
    }
    std::vector<std::byte> packed;
    try {
        packed.reserve(total);
        for (const auto &level : levels) packed.insert(packed.end(), level.rgba8.begin(), level.rgba8.end());
    } catch (...) { return false; }
    return prepare_texture_upload(state(), draw, levels.front().width, levels.front().height,
                                  static_cast<std::uint32_t>(levels.size()), std::move(packed));
}

bool ge_gpu_backend_upload_decoded_texture_chain_packed(const GeGpuDrawDescriptor &draw,
                                                        std::uint32_t width, std::uint32_t height,
                                                        std::uint32_t mip_levels,
                                                        std::vector<std::byte> packed) noexcept {
    return prepare_texture_upload(state(), draw, width, height, mip_levels, std::move(packed));
}
bool ge_gpu_backend_copy_last_texture_rgba(std::span<std::byte> destination) noexcept {
    const Dx12GeState &s = state();
    if (s.last_texture_rgba.empty() || destination.size() < s.last_texture_rgba.size()) return false;
    std::memcpy(destination.data(), s.last_texture_rgba.data(), s.last_texture_rgba.size());
    return true;
}

void ge_gpu_backend_accumulate_color_triangles(
    const GeGpuDrawDescriptor &draw,
    std::span<const GeGpuVertex> triangle_vertices) noexcept {
    Dx12GeState &s = state();
    if (!s.enabled || triangle_vertices.empty() || triangle_vertices.size() % 3u != 0u) return;
    const auto required = geometry_upload_layout(
        (s.vertices.size() + triangle_vertices.size()) * sizeof(Dx12UploadVertex),
        s.packed_0115_vertices.size(), s.raw_model_vertices.size(),
        s.indices.size() * sizeof(std::uint32_t), s.raw_model_draw_count).total_bytes;
    if (required > kGeometryUploadCapacity ||
        s.vertices.size() > std::numeric_limits<std::uint32_t>::max()) {
        ++s.report.game_vertex_overflows;
        return;
    }
    try {
        const bool sampled_texture = draw.texture_enabled && ge_gpu_backend_texture_available(draw);
        const std::uint32_t first = static_cast<std::uint32_t>(s.vertices.size());
        for (const GeGpuVertex &source : triangle_vertices) {
            Dx12UploadVertex vertex = make_upload_vertex(source);
            if (sampled_texture && draw.texture_width != 0u && draw.texture_height != 0u) {
                vertex.u /= static_cast<float>(draw.texture_width);
                vertex.v /= static_cast<float>(draw.texture_height);
            }
            s.vertices.push_back(vertex);
        }
        const std::uint32_t feedback_address = draw.texture_address & 0x001FFFF0u;
        const bool framebuffer_feedback = draw.texture_enabled &&
            find_feedback_target(s, draw.texture_address) != nullptr;
        Dx12Batch batch{};
        batch.draw = draw;
        batch.first_vertex = first;
        batch.vertex_count = static_cast<std::uint32_t>(triangle_vertices.size());
        batch.logical_draw_count = 1u;
        batch.framebuffer_feedback = framebuffer_feedback;
        batch.feedback_address = feedback_address;
        (void)append_or_merge_batch(s, std::move(batch));
        ++s.report.game_draw_calls;
        s.report.game_triangles += triangle_vertices.size() / 3u;
        s.report.game_vertices += triangle_vertices.size();
        if (draw.texture_enabled && sampled_texture) ++s.report.textured_game_draw_calls;
        else if (draw.texture_enabled) ++s.report.game_textured_draws_without_texture;
    } catch (...) {
        ++s.report.game_vertex_overflows;
    }
}

void ge_gpu_backend_accumulate_hardware_triangles(
    const GeGpuDrawDescriptor &draw,
    const GeGpuHardwareTransform &transform,
    std::span<const GeGpuVertex> vertices,
    std::span<const std::uint32_t> triangle_indices) noexcept {
    Dx12GeState &s = state();
    if (!s.enabled || vertices.empty()) return;

    // Native indices are deliberately isolated behind one DX12-only switch.
    // Stage 44.8 changed indexed submission *and* auto-enabled parallel decode
    // in the same regression window, so the original crash never proved the
    // index buffer itself guilty. 45.4 reintroduces only this one optimization;
    // the compatibility launcher can turn it off without rebuilding.
    const bool indexed = use_native_indices(vertices.size(), triangle_indices.size(),
                                            sizeof(Dx12UploadVertex));
    const std::size_t emitted_count = triangle_indices.empty() ? vertices.size()
                                                               : triangle_indices.size();
    if (emitted_count == 0u ||
        (transform.primitive == 4u ? emitted_count < 3u : (emitted_count % 3u) != 0u)) return;
    if (s.vertices.size() > std::numeric_limits<std::uint32_t>::max() ||
        s.indices.size() > std::numeric_limits<std::uint32_t>::max()) {
        ++s.report.game_vertex_overflows;
        return;
    }

    const std::size_t vertices_to_append = indexed ? vertices.size() : emitted_count;
    const std::size_t indices_to_append = indexed ? triangle_indices.size() : 0u;
    const auto required = geometry_upload_layout(
        (s.vertices.size() + vertices_to_append) * sizeof(Dx12UploadVertex),
        s.packed_0115_vertices.size(), s.raw_model_vertices.size(),
        (s.indices.size() + indices_to_append) * sizeof(std::uint32_t),
        s.raw_model_draw_count).total_bytes;
    if (required > kGeometryUploadCapacity) {
        ++s.report.game_vertex_overflows;
        return;
    }

    try {
        const bool sampled_texture = draw.texture_enabled && ge_gpu_backend_texture_available(draw);
        const std::uint32_t first_vertex = static_cast<std::uint32_t>(s.vertices.size());
        const std::uint32_t first_index = static_cast<std::uint32_t>(s.indices.size());

        if (indexed || triangle_indices.empty()) {
            for (const GeGpuVertex &source : vertices)
                s.vertices.push_back(make_upload_vertex(source));
        } else {
            // Exact Stage 44.7 fallback: expand the index stream on the CPU.
            for (std::uint32_t index : triangle_indices) {
                if (static_cast<std::size_t>(index) >= vertices.size()) {
                    ++s.report.game_vertex_overflows;
                    s.vertices.resize(first_vertex);
                    return;
                }
                s.vertices.push_back(make_upload_vertex(vertices[index]));
            }
        }

        if (indexed) {
            for (std::uint32_t index : triangle_indices) {
                if (static_cast<std::size_t>(index) >= vertices.size()) {
                    ++s.report.game_vertex_overflows;
                    s.vertices.resize(first_vertex);
                    s.indices.resize(first_index);
                    return;
                }
                s.indices.push_back(index);
            }
        }

        const std::uint32_t logical = std::max<std::uint32_t>(1u, transform.logical_prim_batches);
        const std::uint32_t feedback_address = draw.texture_address & 0x001FFFF0u;
        const bool framebuffer_feedback = draw.texture_enabled &&
            find_feedback_target(s, draw.texture_address) != nullptr;
        Dx12Batch batch{};
        batch.draw = draw;
        batch.first_vertex = first_vertex;
        batch.vertex_count = static_cast<std::uint32_t>(vertices_to_append);
        batch.first_index = first_index;
        batch.index_count = indexed ? static_cast<std::uint32_t>(triangle_indices.size()) : 0u;
        batch.indexed = indexed;
        batch.logical_draw_count = logical;
        batch.framebuffer_feedback = framebuffer_feedback;
        batch.feedback_address = feedback_address;
        batch.hardware_transform = true;
        batch.transform = transform;
        (void)append_or_merge_batch(s, std::move(batch));

        s.report.game_draw_calls += logical;
        s.report.game_triangles += transform.primitive == 4u
            ? (emitted_count > 2u ? emitted_count - 2u : 0u) : emitted_count / 3u;
        s.report.game_vertices += emitted_count;
        s.report.hw_transform_draw_calls += logical;
        s.report.hw_transform_vertices += vertices.size();
        s.report.hw_transform_prim_batches += logical;
        s.report.hw_transform_unique_vertices_decoded += transform.unique_vertices_decoded;
        s.report.hw_transform_index_reuses += transform.index_reuses;
        if (draw.texture_enabled && sampled_texture) s.report.textured_game_draw_calls += logical;
        else if (draw.texture_enabled) s.report.game_textured_draws_without_texture += logical;
    } catch (...) {
        ++s.report.game_vertex_overflows;
    }
}

bool ge_gpu_backend_accumulate_hardware_packed_0115(
    const GeGpuDrawDescriptor &draw,
    const GeGpuHardwareTransform &transform,
    std::span<const std::byte> packed_vertices,
    std::uint32_t vertex_count,
    std::span<const std::uint32_t> triangle_indices) noexcept {
    Dx12GeState &s = state();
    constexpr std::size_t kPackedStride = 10u;
    if (!s.enabled || vertex_count == 0u ||
        packed_vertices.size() != static_cast<std::size_t>(vertex_count) * kPackedStride)
        return false;

    const bool indexed = use_native_indices(vertex_count, triangle_indices.size(), kPackedStride);
    const std::size_t emitted_count = triangle_indices.empty()
        ? static_cast<std::size_t>(vertex_count) : triangle_indices.size();
    if (emitted_count == 0u ||
        (transform.primitive == 4u ? emitted_count < 3u : (emitted_count % 3u) != 0u)) return false;

    const std::size_t first_packed_byte = s.packed_0115_vertices.size();
    if ((first_packed_byte % kPackedStride) != 0u) return false;
    const std::size_t first_vertex64 = first_packed_byte / kPackedStride;
    if (first_vertex64 > std::numeric_limits<std::uint32_t>::max() ||
        s.indices.size() > std::numeric_limits<std::uint32_t>::max())
        return false;

    const std::size_t packed_append_bytes = indexed || triangle_indices.empty()
        ? packed_vertices.size() : emitted_count * kPackedStride;
    const std::size_t index_append_count = indexed ? triangle_indices.size() : 0u;
    const auto required = geometry_upload_layout(s.vertices.size() * sizeof(Dx12UploadVertex),
        s.packed_0115_vertices.size() + packed_append_bytes, s.raw_model_vertices.size(),
        (s.indices.size() + index_append_count) * sizeof(std::uint32_t),
        s.raw_model_draw_count).total_bytes;
    if (required > kGeometryUploadCapacity) {
        ++s.report.game_vertex_overflows;
        return false;
    }

    const std::uint32_t first_vertex = static_cast<std::uint32_t>(first_vertex64);
    const std::uint32_t first_index = static_cast<std::uint32_t>(s.indices.size());
    try {
        if (indexed || triangle_indices.empty()) {
            s.packed_0115_vertices.insert(s.packed_0115_vertices.end(),
                                          packed_vertices.begin(), packed_vertices.end());
        } else {
            // Compatibility mode keeps Stage 44.7 DrawInstanced semantics while
            // still avoiding CPU vertex conversion: duplicate only the original
            // 10-byte PSP records according to the triangle stream.
            for (std::uint32_t index : triangle_indices) {
                if (index >= vertex_count) {
                    ++s.report.game_vertex_overflows;
                    s.packed_0115_vertices.resize(first_packed_byte);
                    return false;
                }
                const std::byte *source = packed_vertices.data() +
                    static_cast<std::size_t>(index) * kPackedStride;
                s.packed_0115_vertices.insert(s.packed_0115_vertices.end(),
                                               source, source + kPackedStride);
            }
        }
        if (indexed) {
            for (std::uint32_t index : triangle_indices) {
                if (index >= vertex_count) {
                    ++s.report.game_vertex_overflows;
                    s.packed_0115_vertices.resize(first_packed_byte);
                    s.indices.resize(first_index);
                    return false;
                }
                s.indices.push_back(index);
            }
        }

        const std::uint32_t logical = std::max<std::uint32_t>(1u, transform.logical_prim_batches);
        const std::uint32_t feedback_address = draw.texture_address & 0x001FFFF0u;
        const bool framebuffer_feedback = draw.texture_enabled &&
            find_feedback_target(s, draw.texture_address) != nullptr;
        Dx12Batch batch{};
        batch.draw = draw;
        batch.first_vertex = first_vertex;
        batch.vertex_count = static_cast<std::uint32_t>(indexed || triangle_indices.empty()
            ? vertex_count : emitted_count);
        batch.first_index = first_index;
        batch.index_count = indexed ? static_cast<std::uint32_t>(triangle_indices.size()) : 0u;
        batch.indexed = indexed;
        batch.packed_0115 = true;
        batch.logical_draw_count = logical;
        batch.framebuffer_feedback = framebuffer_feedback;
        batch.feedback_address = feedback_address;
        batch.hardware_transform = true;
        batch.transform = transform;
        (void)append_or_merge_batch(s, std::move(batch));

        s.report.game_draw_calls += logical;
        s.report.game_triangles += transform.primitive == 4u
            ? (emitted_count > 2u ? emitted_count - 2u : 0u) : emitted_count / 3u;
        s.report.game_vertices += emitted_count;
        s.report.hw_transform_draw_calls += logical;
        s.report.hw_transform_vertices += vertex_count;
        s.report.hw_transform_prim_batches += logical;
        s.report.hw_transform_unique_vertices_decoded += transform.unique_vertices_decoded;
        s.report.hw_transform_index_reuses += transform.index_reuses;
        if (draw.texture_enabled && ge_gpu_backend_texture_available(draw))
            s.report.textured_game_draw_calls += logical;
        else if (draw.texture_enabled)
            s.report.game_textured_draws_without_texture += logical;
        return true;
    } catch (...) {
        s.packed_0115_vertices.resize(first_packed_byte);
        s.indices.resize(first_index);
        ++s.report.game_vertex_overflows;
        return false;
    }
}

bool ge_gpu_backend_raw_model_supported() noexcept {
    const Dx12GeState &s = state();
    return s.raw_model_enabled && s.enabled && s.raw_model_vertex_shader != nullptr &&
           s.root_signature != nullptr;
}

bool ge_gpu_backend_accumulate_raw_model(
    const GeGpuDrawDescriptor &draw,
    const GeGpuHardwareTransform &transform,
    const GeGpuModelState &model,
    std::span<const std::byte> vertices,
    std::uint32_t vertex_count,
    std::span<const std::uint32_t> triangle_indices) noexcept {
    Dx12GeState &s = state();
    if (!ge_gpu_backend_raw_model_supported() || vertex_count == 0u) return false;
    const std::uint32_t stride = model.format[1];
    if (stride == 0u || vertices.size() != static_cast<std::size_t>(vertex_count) * stride)
        return false;
    const bool indexed = !triangle_indices.empty();
    const std::size_t emitted_count = indexed ? triangle_indices.size() : vertex_count;
    if (emitted_count == 0u ||
        (transform.primitive == 4u ? emitted_count < 3u : (emitted_count % 3u) != 0u))
        return false;
    if (s.raw_model_draw_count >= 4096u ||
        s.raw_model_vertices.size() > std::numeric_limits<std::uint32_t>::max() - vertices.size() ||
        s.indices.size() > std::numeric_limits<std::uint32_t>::max() - triangle_indices.size()) return false;

    const std::size_t raw_first = s.raw_model_vertices.size();
    const std::size_t first_index = s.indices.size();
    const std::size_t padded_append = (vertices.size() + 3u) & ~std::size_t{3u};
    const std::size_t required = geometry_upload_layout(
        s.vertices.size() * sizeof(Dx12UploadVertex), s.packed_0115_vertices.size(),
        raw_first + padded_append,
        (first_index + triangle_indices.size()) * sizeof(std::uint32_t),
        s.raw_model_draw_count + 1u).total_bytes;
    if (required > kGeometryUploadCapacity) return false;
    try {
        s.raw_model_vertices.insert(s.raw_model_vertices.end(), vertices.begin(), vertices.end());
        while ((s.raw_model_vertices.size() & 3u) != 0u) s.raw_model_vertices.push_back(std::byte{0});
        for (std::uint32_t index : triangle_indices) {
            if (index >= vertex_count) {
                s.raw_model_vertices.resize(raw_first);
                s.indices.resize(first_index);
                return false;
            }
            s.indices.push_back(index);
        }
        Dx12Batch batch{};
        batch.draw = draw;
        batch.vertex_count = vertex_count;
        batch.first_index = static_cast<std::uint32_t>(first_index);
        batch.index_count = indexed ? static_cast<std::uint32_t>(triangle_indices.size()) : 0u;
        batch.indexed = indexed;
        batch.raw_model = true;
        batch.first_raw_byte = static_cast<std::uint32_t>(raw_first);
        batch.raw_stride = stride;
        batch.raw_model_slot = static_cast<std::uint32_t>(s.raw_model_states.size());
        GeGpuModelState model_snapshot = model;
        model_snapshot.format[2] = batch.first_raw_byte;
        s.raw_model_states.push_back(model_snapshot);
        batch.logical_draw_count = std::max<std::uint32_t>(1u, transform.logical_prim_batches);
        batch.framebuffer_feedback = draw.texture_enabled &&
            find_feedback_target(s, draw.texture_address) != nullptr;
        batch.feedback_address = draw.texture_address & 0x001FFFF0u;
        batch.hardware_transform = true;
        batch.transform = transform;
        s.batches.push_back(std::move(batch));
        ++s.raw_model_draw_count;
        const std::uint32_t logical = std::max<std::uint32_t>(1u, transform.logical_prim_batches);
        ++s.report.raw_model_draw_calls;
        s.report.raw_model_vertices += vertex_count;
        s.report.game_draw_calls += logical;
        s.report.game_triangles += transform.primitive == 4u
            ? (emitted_count > 2u ? emitted_count - 2u : 0u) : emitted_count / 3u;
        s.report.game_vertices += emitted_count;
        s.report.hw_transform_draw_calls += logical;
        s.report.hw_transform_vertices += vertex_count;
        s.report.hw_transform_prim_batches += logical;
        s.report.hw_transform_unique_vertices_decoded += transform.unique_vertices_decoded;
        s.report.hw_transform_index_reuses += transform.index_reuses;
        return true;
    } catch (...) {
        s.raw_model_vertices.resize(raw_first);
        if (s.raw_model_states.size() > s.raw_model_draw_count)
            s.raw_model_states.resize(s.raw_model_draw_count);
        s.indices.resize(first_index);
        ++s.report.game_vertex_overflows;
        return false;
    }
}

void ge_gpu_backend_set_native_window(void *native_window) noexcept {
    Dx12GeState &s = state();
    const HWND window = s.use_window_copy ? nullptr : static_cast<HWND>(native_window);
    if (s.native_window != window && s.swapchain) {
        std::string error;
        if (!wait_for_gpu(s, error) && s.device && SUCCEEDED(s.device->GetDeviceRemovedReason())) {
            stop_backend_submissions(s);
            runtime_log_error("dx12 window transition", error);
            return;
        }
    }
    s.menu_readback = false;
    if (!window && s.enabled) {
        try {
            std::string error;
            s.menu_readback = s.pending_readback_fence != 0u || ensure_frame_readback(s, error);
            if (!s.menu_readback) runtime_log_error("dx12 menu readback", error);
        } catch (const std::exception &error) {
            runtime_log_error("dx12 menu readback", error.what());
        }
    }
    if (s.native_window == window) return;
    s.temporal.epoch = 0;
    s.temporal.composed_world.last_render_epoch = 0;
    if (s.swapchain) {
        release_swapchain_buffers(s);
        s.swapchain.Reset();
        close_xefg_context(s.xefg);
        s.swap_rtv_heap.Reset();
        s.swap_width = s.swap_height = 0u;
        s.direct_present_ok = false;
        s.presented_framebuffer = 0u;
        s.missed_display_intervals = 0u;
        s.report.swapchain_active = false;
    }
    s.native_window = window;
}

void ge_gpu_backend_set_display_framebuffer(std::uint32_t address) noexcept {
    Dx12GeState &s = state();
    s.display_framebuffer = address & 0x001FFFF0u;
    if (!s.enabled || !s.device) return;
    std::string error;
    if (!ensure_framebuffer_target(s, s.display_framebuffer, error) && !error.empty())
        runtime_log_error("dx12 display framebuffer", error);
    note_framebuffer_logical_extent(s, s.display_framebuffer,
                                    kReferenceWidth, kReferenceHeight);
}

bool ge_gpu_backend_finish_color_frame(std::uint64_t vblank) noexcept {
    Dx12GeState &s = state();
    const Dx12PerfScope timing(s.report.perf_finish_frame_calls, s.report.perf_finish_frame_ns);
    const bool readback = s.readback_enabled || s.menu_readback;
    if (!s.enabled || !s.device) {
        clear_accumulation(s);
        ++s.frame_epoch;
        return false;
    }
    // Keep the explicit readback-only path independent of the swapchain and menu capture.
    const bool async_copy = s.asynchronous_window_copy && s.readback_enabled && !s.native_window;
    const bool previous_readback_ready = poll_window_readback(s, async_copy);
    if (async_copy && Dx12PerfScope::timing_enabled() && vblank % 120u == 0u)
        write_frame_diagnostic("[dx12-window-copy] vblank=%llu busy_intervals=%llu\n",
                               static_cast<unsigned long long>(vblank),
                               static_cast<unsigned long long>(s.busy_readback_intervals));
    if (Dx12PerfScope::timing_enabled() && vblank % 60u == 0u) {
        DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
        if (query_local_video_memory(s, memory))
            write_frame_diagnostic("[gpu-memory] vblank=%llu local_bytes=%llu budget_bytes=%llu "
                                   "texture_bytes=%llu texture_count=%zu target_count=%zu "
                                   "texture_heap_bytes=%llu placed_textures=%llu texture_heap_resets=%llu reserve_hits=%u\n",
                         static_cast<unsigned long long>(vblank), static_cast<unsigned long long>(memory.CurrentUsage),
                         static_cast<unsigned long long>(memory.Budget),
                         static_cast<unsigned long long>(s.texture_cache_bytes), s.textures.size(), s.frame_targets.size(),
                         static_cast<unsigned long long>(s.texture_heap_pages.size() * kTextureHeapPageSize),
                         static_cast<unsigned long long>(s.placed_texture_creates),
                         static_cast<unsigned long long>(s.texture_heap_resets), s.texture_reserve_hits);
        else
            write_frame_diagnostic("[gpu-memory] vblank=%llu local_bytes=unavailable\n",
                                   static_cast<unsigned long long>(vblank));
    }
    if ((s.vertices.empty() && s.packed_0115_vertices.empty() &&
         s.raw_model_vertices.empty()) || s.batches.empty()) {
        if (++s.missed_display_intervals > 4u) {
            s.direct_present_ok = false;
            s.presented_framebuffer = 0u;
        }
        clear_accumulation(s);
        ++s.frame_epoch;
        return previous_readback_ready;
    }

    const std::size_t vertex_bytes = s.vertices.size() * sizeof(Dx12UploadVertex);
    const std::size_t packed_bytes = s.packed_0115_vertices.size();
    const std::size_t raw_model_bytes = s.raw_model_vertices.size();
    const std::size_t index_bytes = s.indices.size() * sizeof(std::uint32_t);
    const GeometryUploadLayout upload_layout = geometry_upload_layout(
        vertex_bytes, packed_bytes, raw_model_bytes, index_bytes, s.raw_model_draw_count);
    const std::size_t packed_offset = upload_layout.packed_offset;
    const std::size_t raw_model_offset = upload_layout.raw_offset;
    const std::size_t index_offset = upload_layout.index_offset;
    const std::size_t bytes = upload_layout.total_bytes;
    if (bytes > kGeometryUploadCapacity) {
        ++s.report.game_vertex_overflows;
        clear_accumulation(s);
        ++s.frame_epoch;
        return previous_readback_ready;
    }

    // Targets are registered once in ge_gpu_backend_record_draw(). Stage 44.6
    // repeated the same unordered_map/resource checks for every batch here,
    // doubling hot frontend bookkeeping before command recording even began.
    Dx12FramebufferTarget *display_target = find_framebuffer_target(s, s.display_framebuffer);

    Dx12FrameResources &frame = s.frames[s.frame_cursor];
    std::string error;
    if (!wait_for_fence(s, frame.fence_value, error)) {
        runtime_log_error("dx12 ge frame wait", error);
        clear_accumulation(s);
        return false;
    }
    log_completed_gpu_execution(s, frame);
    frame.transient_resources.clear();
    frame.texture_upload_cursor = 0u;
    frame.raw_model_descriptor_cursor = 0u;
    if (frame.mapped_upload == nullptr ||
        (s.texture_upload_ring_enabled && frame.mapped_texture_upload == nullptr)) {
        runtime_log_error("dx12 ge", "frame upload arena is not mapped");
        clear_accumulation(s);
        return false;
    }
    if (vertex_bytes != 0u)
        std::memcpy(frame.mapped_upload, s.vertices.data(), vertex_bytes);
    if (packed_bytes != 0u)
        std::memcpy(frame.mapped_upload + packed_offset, s.packed_0115_vertices.data(), packed_bytes);
    if (raw_model_bytes != 0u)
        std::memcpy(frame.mapped_upload + raw_model_offset, s.raw_model_vertices.data(), raw_model_bytes);
    if (index_bytes != 0u)
        std::memcpy(frame.mapped_upload + index_offset, s.indices.data(), index_bytes);
    for (Dx12Batch &batch : s.batches) {
        if (!batch.raw_model) continue;
        const std::size_t model_constant_offset = upload_layout.model_constants_offset +
            static_cast<std::size_t>(batch.raw_model_slot) * kRawModelConstantStride;
        if (batch.raw_model_slot >= s.raw_model_states.size()) {
            runtime_log_error("dx12 raw model", "model-state slot is invalid");
            clear_accumulation(s);
            return false;
        }
        std::memcpy(frame.mapped_upload + model_constant_offset,
                    &s.raw_model_states[batch.raw_model_slot], sizeof(GeGpuModelState));
    }

    bool direct_possible = false;
    s.xefg.composite_ready = false;
    if (s.native_window != nullptr) {
        std::string present_error;
        direct_possible = ensure_swapchain(s, present_error);
        if (!direct_possible && !present_error.empty())
            runtime_log_error("dx12 ge swapchain", present_error);
    }

    HRESULT hr = frame.allocator->Reset();
    if (FAILED(hr)) {
        runtime_log_error("dx12 ge", hr_text(hr, "CommandAllocator::Reset"));
        clear_accumulation(s);
        return false;
    }
    hr = s.list->Reset(frame.allocator.Get(), nullptr);
    if (FAILED(hr)) {
        runtime_log_error("dx12 ge", hr_text(hr, "CommandList::Reset"));
        clear_accumulation(s);
        return false;
    }

    // The direct-queue span covers commands in this list, from texture copies
    // through rendering/composition. DXGI Present and the resolve itself are outside it.
    const bool time_gpu_execution = s.gpu_timestamp_frequency != 0u;
    if (time_gpu_execution)
        s.list->EndQuery(frame.gpu_timestamp_queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0u);
    record_pending_texture_uploads(s, frame);

    const D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(s.target_width),
                                  static_cast<float>(s.target_height), 0.0f, 1.0f};
    s.list->RSSetViewports(1u, &viewport);
    const D3D12_VERTEX_BUFFER_VIEW vb{
        frame.upload_buffer->GetGPUVirtualAddress(), static_cast<UINT>(vertex_bytes),
        static_cast<UINT>(sizeof(Dx12UploadVertex))};
    const D3D12_VERTEX_BUFFER_VIEW packed_vb{
        frame.upload_buffer->GetGPUVirtualAddress() + packed_offset,
        static_cast<UINT>(packed_bytes), 10u};
    D3D12_INDEX_BUFFER_VIEW ib{};
    if (index_bytes != 0u) {
        ib.BufferLocation = frame.upload_buffer->GetGPUVirtualAddress() + index_offset;
        ib.SizeInBytes = static_cast<UINT>(index_bytes);
        ib.Format = DXGI_FORMAT_R32_UINT;
        s.list->IASetIndexBuffer(&ib);
    }
    s.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    s.list->SetGraphicsRootSignature(s.root_signature.Get());
    ID3D12DescriptorHeap *descriptor_heaps[]{s.srv_heap.Get(), s.sampler_heap.Get()};
    s.list->SetDescriptorHeaps(2u, descriptor_heaps);

    if (s.raw_model_draw_count != 0u) {
        if ((raw_model_bytes & 3u) != 0u) {
            runtime_log_error("dx12 raw model", "raw vertex stream is not DWORD padded");
            clear_accumulation(s);
            return false;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC raw_srv{};
        raw_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        raw_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        raw_srv.Format = DXGI_FORMAT_R32_TYPELESS;
        raw_srv.Buffer.FirstElement = raw_model_offset / sizeof(std::uint32_t);
        raw_srv.Buffer.NumElements = static_cast<UINT>(raw_model_bytes / sizeof(std::uint32_t));
        raw_srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        const UINT descriptor_base = kSrvCapacity + s.frame_cursor * kRawModelDescriptorsPerFrame;
        for (Dx12Batch &batch : s.batches) {
            if (!batch.raw_model) continue;
            if (frame.raw_model_descriptor_cursor + 2u > kRawModelDescriptorsPerFrame) {
                runtime_log_error("dx12 raw model", "per-frame descriptor reservation exhausted");
                clear_accumulation(s);
                return false;
            }
            const UINT slot = descriptor_base + frame.raw_model_descriptor_cursor;
            frame.raw_model_descriptor_cursor += 2u;
            batch.raw_descriptor_index = slot;
            s.device->CreateShaderResourceView(frame.upload_buffer.Get(), &raw_srv, srv_cpu(s, slot));
            D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
            const std::size_t model_constant_offset = upload_layout.model_constants_offset +
                static_cast<std::size_t>(batch.raw_model_slot) * kRawModelConstantStride;
            cbv.BufferLocation = frame.upload_buffer->GetGPUVirtualAddress() + model_constant_offset;
            cbv.SizeInBytes = static_cast<UINT>(kRawModelConstantStride);
            s.device->CreateConstantBufferView(&cbv, srv_cpu(s, slot + 1u));
        }
    }

    ID3D12PipelineState *active_pipeline = nullptr;
    std::uint64_t active_pipeline_key = std::numeric_limits<std::uint64_t>::max();
    Dx12FramebufferTarget *current_target = nullptr;
    std::uint32_t current_address = 0xFFFFFFFFu;
    std::uint32_t executed_batches = 0u;
    std::uint32_t bound_srv = std::numeric_limits<std::uint32_t>::max();
    std::uint32_t bound_sampler = std::numeric_limits<std::uint32_t>::max();
    Dx12TransformConstants active_transform{};
    bool active_transform_valid = false;
    Dx12PixelConstants active_pixel{};
    bool active_pixel_valid = false;
    D3D12_RECT active_scissor{};
    bool active_scissor_valid = false;
    std::uint32_t active_blend_fix = std::numeric_limits<std::uint32_t>::max();
    bool active_packed_0115 = false;
    bool active_raw_model = false;
    bool active_vertex_layout_valid = false;
    D3D12_PRIMITIVE_TOPOLOGY active_topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    bool touched_display = false;
    const CloudCameraCandidate *cloud_camera = select_cloud_camera(s);
    const Dx12Batch *scene_end = nullptr;
    const bool reconstruct_world = s.temporal.resolve_pipeline && s.temporal.reconstructing();
    if ((reconstruct_world || s.xefg.requested || s.dlss_fg.requested) && cloud_camera && !s.menu_readback) {
        const auto end = std::find_if(s.batches.rbegin(), s.batches.rend(), [](const Dx12Batch &batch) {
            return (batch.draw.framebuffer_address & 0x001ffff0u) == kVcsWorldFramebuffer &&
                   !batch.draw.through && !batch.draw.clear_mode && batch.draw.depth_test_enabled;
        });
        if (end != s.batches.rend()) scene_end = &*end;
    }
    const auto jitter = scene_end && reconstruct_world ? ge_temporal_jitter(s.temporal.upscale_frames)
                                                       : std::array<float, 2>{};
    const std::array<float, 2> jitter_ndc{
        2.0f * jitter[0] / std::max<std::uint32_t>(1u, s.world_canvas_width),
        2.0f * jitter[1] / std::max<std::uint32_t>(1u, s.world_canvas_height)};
    bool temporal_readback = false;
    bool display_upscaled = false;
    const auto invalidate_draw_bindings = [&] {
        active_pipeline = nullptr;
        active_pipeline_key = std::numeric_limits<std::uint64_t>::max();
        bound_srv = bound_sampler = std::numeric_limits<std::uint32_t>::max();
        active_transform_valid = false;
        active_pixel_valid = false;
        active_scissor_valid = false;
        active_blend_fix = std::numeric_limits<std::uint32_t>::max();
        active_vertex_layout_valid = false;
        active_raw_model = false;
        active_topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    };
    const char *trace_route = std::getenv("PSPRECOMP_DX12_TEMPORAL_ROUTE");
    if (trace_route && *trace_route == '1' && cloud_camera &&
        (s.temporal.scene_frames == 245u || s.temporal.scene_frames == 670u)) {
        std::ostringstream route;
        route << "dx12 temporal route frame=" << s.temporal.scene_frames
              << " display=0x" << std::hex << s.display_framebuffer;
        for (std::size_t i = 0; i < s.batches.size(); ++i) {
            const auto &item = s.batches[i];
            const auto address = item.draw.framebuffer_address & 0x001FFFF0u;
            if (!item.framebuffer_feedback && !item.draw.through) continue;
            if (item.draw.through && !item.framebuffer_feedback && address != cloud_camera->target) continue;
            route << ' ' << std::dec << i << ':' << std::hex << address;
            if (item.framebuffer_feedback)
                route << "<-" << item.feedback_address << '(' << std::dec
                      << item.draw.texture_width << 'x' << item.draw.texture_height << ')';
            if (item.draw.through) route << 'T';
        }
        runtime_log_line(route.str());
    }
    const CloudShaderConstants clouds = cloud_present_constants(s);
    // The temporal upscalers also collect the world camera. Only change GE
    // bindings when the cloud pass can actually bind and draw into the world.
    const bool cloud_pass_ready = cloud_camera != nullptr &&
        (std::bit_cast<std::uint32_t>(clouds.camera_settings[3]) & 0x10000u) != 0u &&
        s.cloud_history[0].image && s.cloud_history[1].image && s.cloud_march.image &&
        s.cloud_target_pipeline && s.cloud_resolve_pipeline && s.cloud_composite_pipeline;
    const std::uint32_t cloud_target_address = cloud_camera != nullptr
        ? cloud_camera->target : 0u;
    bool clouds_injected = false;
    bool cloud_depth_writing_world_seen = false;
    static bool cloud_trace_done = false;
    const bool trace_cloud_frame = !cloud_trace_done && cloud_camera != nullptr &&
        vcs_configuration().volumetric_clouds.enabled;
    std::size_t cloud_batch_index = 0u;
    if (trace_cloud_frame) {
        std::ostringstream line;
        line << "CLOUD_TRACE build=temporal-fading-v4 frame=" << s.frame_epoch
             << " selected=0x" << std::hex << cloud_target_address
             << " display=0x" << s.display_framebuffer << std::dec
             << " batches=" << s.batches.size();
        runtime_log_line(line.str());
    }

    constexpr float black[4]{0.0f, 0.0f, 0.0f, 1.0f};
    for (const Dx12Batch &batch : s.batches) {
        const std::uint32_t address = batch.draw.framebuffer_address & 0x001FFFF0u;
        const bool cloud_target_batch = cloud_pass_ready && address == cloud_target_address;
        if (trace_cloud_frame && (cloud_target_batch || address == s.display_framebuffer)) {
            std::ostringstream line;
            line << "CLOUD_BATCH i=" << cloud_batch_index << " target=0x" << std::hex
                 << address << std::dec << " clear=" << batch.draw.clear_mode
                 << " depth_test=" << batch.draw.depth_test_enabled
                 << " depth_write=" << batch.draw.depth_write_enabled
                 << " blend=" << batch.draw.blend_enabled
                 << " alpha_test=" << batch.draw.alpha_test_enabled
                 << " feedback=" << batch.framebuffer_feedback;
            runtime_log_line(line.str());
        }
        // Captured VCS frame: opaque/alpha-tested world geometry is the run
        // with depth writes (batches 2..92); FadingEntities starts at the first
        // depth-tested draw without depth writes (batch 93). Blend and alpha
        // test stay enabled throughout and cannot identify this boundary.
        if (cloud_target_batch && !batch.draw.clear_mode &&
            batch.draw.depth_test_enabled && batch.draw.depth_write_enabled)
            cloud_depth_writing_world_seen = true;
        const bool fading_entities_boundary = cloud_target_batch &&
            cloud_depth_writing_world_seen && !batch.draw.clear_mode &&
            batch.draw.depth_test_enabled && !batch.draw.depth_write_enabled;
        if (!clouds_injected && fading_entities_boundary) {
            if (trace_cloud_frame) {
                runtime_log_line("CLOUD_INJECT before_batch=" +
                                 std::to_string(cloud_batch_index) +
                                 " reason=fading_entities");
            }
            if (Dx12FramebufferTarget *cloud_target =
                    find_framebuffer_target(s, cloud_target_address);
                cloud_target != nullptr && cloud_target->color && cloud_target->depth) {
                if (current_target != nullptr && current_target != cloud_target)
                    resolve_target_for_sampling(s, *current_target, false);
                record_clouds_into_world_target(s, *cloud_target, clouds);
                // The cloud passes use their own 62-DWORD root layout. Restore
                // the GE layout before recording the first FadingEntities draw;
                // all cached bindings below are invalidated and repopulated.
                s.list->SetGraphicsRootSignature(s.root_signature.Get());
                current_target = cloud_target;
                current_address = cloud_target_address;
                clouds_injected = true;
                invalidate_draw_bindings();
            }
        }
        ++cloud_batch_index;
        Dx12FramebufferTarget *target = address == current_address
            ? current_target : find_framebuffer_target(s, address);
        if (address == kVcsWorldFramebuffer && s.temporal.composed_world.last_render_epoch == s.frame_epoch)
            target = &s.temporal.composed_world;
        if (target == nullptr || !target->color || !target->depth) continue;

        if (direct_possible && address == s.display_framebuffer &&
            record_xefg_inputs(s, batch, *target, current_target)) {
            s.list->SetGraphicsRootSignature(s.root_signature.Get());
            s.list->SetDescriptorHeaps(2u, descriptor_heaps);
            current_target = nullptr;
            current_address = 0xffffffffu;
            invalidate_draw_bindings();
        }

        if (current_target != target) {
            if (current_target != nullptr)
                resolve_target_for_sampling(s, *current_target, false);
            prepare_target_for_render(s, *target);
            const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_cpu(s, target->rtv_index);
            const D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsv_cpu(s, target->dsv_index);
            s.list->OMSetRenderTargets(1u, &rtv, FALSE, &dsv);
            const D3D12_VIEWPORT target_viewport{0.0f, 0.0f, static_cast<float>(target->width),
                                                 static_cast<float>(target->height), 0.0f, 1.0f};
            s.list->RSSetViewports(1u, &target_viewport);

            // PSP EDRAM persists even when this surface is being scanned out.
            // A blended draw can use the existing color as its destination.
            // Initialize new targets once and leave later color clears to the GE.
            const bool first_ever_use = target->last_render_epoch == 0u;
            const bool first_use_this_frame = target->last_render_epoch != s.frame_epoch;
            if (first_use_this_frame) {
                if (first_ever_use)
                    s.list->ClearRenderTargetView(rtv, black, 0u, nullptr);
                s.list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0u, 0u, nullptr);
                target->last_render_epoch = s.frame_epoch;
            }
            current_target = target;
            current_address = address;
            bound_srv = std::numeric_limits<std::uint32_t>::max();
            bound_sampler = std::numeric_limits<std::uint32_t>::max();
        }

        if (address == s.display_framebuffer) touched_display = true;

        const D3D12_PRIMITIVE_TOPOLOGY topology =
            batch.hardware_transform && batch.transform.primitive == 4u
                ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP
                : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        if (topology != active_topology) {
            s.list->IASetPrimitiveTopology(topology);
            active_topology = topology;
        }

        if (!active_vertex_layout_valid || active_raw_model != batch.raw_model ||
            active_packed_0115 != batch.packed_0115) {
            if (!batch.raw_model) {
                const D3D12_VERTEX_BUFFER_VIEW &active_vb = batch.packed_0115 ? packed_vb : vb;
                s.list->IASetVertexBuffers(0u, 1u, &active_vb);
            }
            active_packed_0115 = batch.raw_model ? false : batch.packed_0115;
            active_raw_model = batch.raw_model;
            active_vertex_layout_valid = true;
        }

        const bool batch_cull = batch.hardware_transform && batch.transform.cull_enabled;
        const bool batch_accept_ccw = batch_cull && batch.transform.accept_counter_clockwise;
        const std::uint64_t batch_pipeline_key = pipeline_key(batch.draw) |
            (batch.packed_0115 ? (std::uint64_t{1} << 63u) : 0u) |
            (batch_cull ? (std::uint64_t{1} << 62u) : 0u) |
            (batch_accept_ccw ? (std::uint64_t{1} << 61u) : 0u) |
            (batch.raw_model ? (std::uint64_t{1} << 60u) : 0u);
        if (active_pipeline == nullptr || batch_pipeline_key != active_pipeline_key) {
            ID3D12PipelineState *pipeline = pipeline_for(
                s, batch.draw, batch.packed_0115, batch_cull, batch_accept_ccw,
                batch.raw_model, error);
            if (pipeline == nullptr) {
                runtime_log_error("dx12 ge pipeline", error);
                continue;
            }
            if (pipeline != active_pipeline)
                s.list->SetPipelineState(pipeline);
            active_pipeline = pipeline;
            active_pipeline_key = batch_pipeline_key;
        }

        std::uint32_t srv_index = 0u;
        std::uint32_t sampler_index = 0u;
        if (batch.draw.texture_enabled) {
            const std::uint32_t feedback_address = batch.feedback_address;
            Dx12FramebufferTarget *feedback = batch.framebuffer_feedback
                ? find_framebuffer_target(s, feedback_address) : nullptr;
            auto &composed = s.temporal.composed_world;
            if (feedback && feedback_address == kVcsWorldFramebuffer && composed.last_render_epoch != 0u &&
                composed.last_render_epoch == feedback->last_render_epoch) {
                feedback = &composed;
                if (address == s.display_framebuffer) display_upscaled = true;
            }
            if (feedback != nullptr && feedback->color) {
                sampler_index = ensure_sampler(s, batch.draw);
                if (feedback == current_target) {
                    // D3D12 cannot sample the target while it is bound for
                    // writing. Resolve MSAA first (if active), snapshot the
                    // single-sample image GPU->GPU, then resume rendering.
                    std::string feedback_error;
                    if (ensure_feedback_copy(s, *feedback, feedback_error)) {
                        resolve_target_for_sampling(s, *feedback, false);
                        transition(s.list.Get(), feedback->color.Get(), feedback->color_state,
                                   D3D12_RESOURCE_STATE_COPY_SOURCE);
                        feedback->color_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
                        transition(s.list.Get(), feedback->feedback_copy.Get(), feedback->feedback_state,
                                   D3D12_RESOURCE_STATE_COPY_DEST);
                        feedback->feedback_state = D3D12_RESOURCE_STATE_COPY_DEST;
                        s.list->CopyResource(feedback->feedback_copy.Get(), feedback->color.Get());
                        transition(s.list.Get(), feedback->feedback_copy.Get(), feedback->feedback_state,
                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                        feedback->feedback_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                        transition(s.list.Get(), feedback->color.Get(), feedback->color_state,
                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                        feedback->color_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                        prepare_target_for_render(s, *feedback);
                        const D3D12_CPU_DESCRIPTOR_HANDLE self_rtv = rtv_cpu(s, feedback->rtv_index);
                        const D3D12_CPU_DESCRIPTOR_HANDLE self_dsv = dsv_cpu(s, feedback->dsv_index);
                        s.list->OMSetRenderTargets(1u, &self_rtv, FALSE, &self_dsv);
                        srv_index = feedback->feedback_srv_index;
                        ++s.report.vram_feedback_refreshes;
                        ++s.report.dx12_gpu_feedback_draws;
                        ++s.report.dx12_self_feedback_snapshots;
                    } else if (!feedback_error.empty()) {
                        runtime_log_error("dx12 self-feedback", feedback_error);
                    }
                } else {
                    resolve_target_for_sampling(s, *feedback, false);
                    srv_index = feedback->srv_index;
                    ++s.report.vram_feedback_refreshes;
                    ++s.report.dx12_gpu_feedback_draws;
                }
                if (feedback_address == s.display_framebuffer)
                    ++s.report.display_framebuffer_sampled_draws;
            } else {
                if (Dx12Texture *texture = find_cached_texture(s, texture_key(batch.draw));
                    texture != nullptr && texture->image &&
                    (texture->pixels().empty() || texture->upload_recorded)) {
                    srv_index = texture->srv_index;
                    sampler_index = texture->sampler_index;
                }
            }
        }
        if (srv_index != bound_srv) {
            s.list->SetGraphicsRootDescriptorTable(0u, srv_gpu(s, srv_index));
            bound_srv = srv_index;
        }
        if (sampler_index != bound_sampler) {
            s.list->SetGraphicsRootDescriptorTable(1u, sampler_gpu(s, sampler_index));
            bound_sampler = sampler_index;
        }
        if (batch.raw_model)
            s.list->SetGraphicsRootDescriptorTable(4u, srv_gpu(s, batch.raw_descriptor_index));

        const std::uint32_t logical_width = current_target != nullptr && current_target->logical_width != 0u
            ? current_target->logical_width : kReferenceWidth;
        const std::uint32_t logical_height = current_target != nullptr && current_target->logical_height != 0u
            ? current_target->logical_height : kReferenceHeight;
        const Dx12TransformConstants draw_transform =
            make_transform_constants(batch, logical_width, logical_height,
                scene_end && address == kVcsWorldFramebuffer && !batch.draw.through && !batch.draw.clear_mode &&
                        current_target != &s.temporal.composed_world
                    ? jitter_ndc : std::array<float, 2>{});
        if (!active_transform_valid ||
            std::memcmp(&draw_transform, &active_transform, sizeof(draw_transform)) != 0) {
            s.list->SetGraphicsRoot32BitConstants(
                2u, 40u, &draw_transform, 0u);
            active_transform = draw_transform;
            active_transform_valid = true;
        }

        const Dx12PixelConstants pixel_state = make_pixel_constants(batch.draw, srv_index != 0u);
        if (!active_pixel_valid ||
            std::memcmp(&pixel_state, &active_pixel, sizeof(pixel_state)) != 0) {
            s.list->SetGraphicsRoot32BitConstants(3u, 5u, &pixel_state, 0u);
            active_pixel = pixel_state;
            active_pixel_valid = true;
        }

        const auto scale_x = [&](std::int32_t value) {
            return static_cast<LONG>(std::clamp<std::int64_t>(
                static_cast<std::int64_t>(value) * current_target->width /
                    std::max<std::uint32_t>(1u, logical_width),
                0, static_cast<std::int64_t>(current_target->width)));
        };
        const auto scale_y = [&](std::int32_t value) {
            return static_cast<LONG>(std::clamp<std::int64_t>(
                static_cast<std::int64_t>(value) * current_target->height /
                    std::max<std::uint32_t>(1u, logical_height),
                0, static_cast<std::int64_t>(current_target->height)));
        };
        D3D12_RECT scissor{
            scale_x(batch.draw.scissor_x0), scale_y(batch.draw.scissor_y0),
            scale_x(batch.draw.scissor_x1 + 1), scale_y(batch.draw.scissor_y1 + 1)};
        if (scissor.right <= scissor.left || scissor.bottom <= scissor.top) continue;
        if (!active_scissor_valid ||
            std::memcmp(&scissor, &active_scissor, sizeof(scissor)) != 0) {
            s.list->RSSetScissorRects(1u, &scissor);
            active_scissor = scissor;
            active_scissor_valid = true;
        }
        if (blend_variant(batch.draw) == 4u) {
            const std::uint32_t fix = batch.draw.blend_fix_source & 0x00FFFFFFu;
            if (fix != active_blend_fix) {
                const float factors[4]{
                    static_cast<float>(fix & 0xFFu) / 255.0f,
                    static_cast<float>((fix >> 8u) & 0xFFu) / 255.0f,
                    static_cast<float>((fix >> 16u) & 0xFFu) / 255.0f,
                    1.0f};
                s.list->OMSetBlendFactor(factors);
                active_blend_fix = fix;
            }
        }
        if (batch.indexed)
            s.list->DrawIndexedInstanced(batch.index_count, 1u, batch.first_index,
                                         batch.raw_model ? 0 : static_cast<INT>(batch.first_vertex), 0u);
        else if (batch.raw_model)
            s.list->DrawInstanced(batch.vertex_count, 1u, 0u, 0u);
        else
            s.list->DrawInstanced(batch.vertex_count, 1u, batch.first_vertex, 0u);
        ++executed_batches;

        if (&batch == scene_end) {
            // The subsequent 2D draws use the reconstructed scene as their
            // target, so fonts, radar and overlays rasterize at output scale.
            temporal_readback = record_temporal_inputs(s, *cloud_camera, jitter);
            s.list->SetGraphicsRootSignature(s.root_signature.Get());
            s.list->SetDescriptorHeaps(2u, descriptor_heaps);
            if (index_bytes) s.list->IASetIndexBuffer(&ib);
            current_target = nullptr;
            current_address = 0xffffffffu;
            invalidate_draw_bindings();
        }

        if (batch.draw.depth_test_enabled) s.report.depth_tested_game_draw_calls += batch.logical_draw_count;
        if (batch.draw.depth_write_enabled) s.report.depth_writing_game_draw_calls += batch.logical_draw_count;
        if (batch.draw.alpha_test_enabled) s.report.alpha_tested_game_draw_calls += batch.logical_draw_count;
        switch (blend_variant(batch.draw)) {
        case 1u: s.report.standard_alpha_blended_game_draw_calls += batch.logical_draw_count; break;
        case 2u: s.report.fixed_replace_blended_game_draw_calls += batch.logical_draw_count; break;
        case 3u: s.report.additive_blended_game_draw_calls += batch.logical_draw_count; break;
        default: break;
        }
        if (batch.draw.fog_enabled) s.report.fogged_game_draw_calls += batch.logical_draw_count;
        if (srv_index != 0u) {
            const std::uint32_t submitted_vertices = batch.indexed ? batch.index_count : batch.vertex_count;
            s.report.textured_game_triangles +=
                batch.hardware_transform && batch.transform.primitive == 4u
                    ? (submitted_vertices > 2u ? submitted_vertices - 2u : 0u)
                    : submitted_vertices / 3u;
            s.report.textured_game_vertices += submitted_vertices;
            switch (batch.draw.texture_function & 7u) {
            case 0u: s.report.modulate_texture_game_draw_calls += batch.logical_draw_count; break;
            case 1u: s.report.decal_texture_game_draw_calls += batch.logical_draw_count; break;
            case 2u: s.report.blend_texture_game_draw_calls += batch.logical_draw_count; break;
            case 3u: s.report.replace_texture_game_draw_calls += batch.logical_draw_count; break;
            case 4u: s.report.add_texture_game_draw_calls += batch.logical_draw_count; break;
            default: ++s.report.unsupported_texture_function_game_draw_calls; break;
            }
            if (batch.draw.texture_double_color)
                s.report.double_color_texture_game_draw_calls += batch.logical_draw_count;
            if (batch.draw.texture_mipmap_enabled) {
                s.report.mipmapped_game_draw_calls += batch.logical_draw_count;
                if (batch.draw.texture_mipmap_linear)
                    s.report.mip_linear_game_draw_calls += batch.logical_draw_count;
            }
        }
    }
    if (trace_cloud_frame) {
        runtime_log_line(std::string("CLOUD_TRACE_END injected=") +
                         (clouds_injected ? "1" : "0"));
        cloud_trace_done = true;
    }

    if (current_target != nullptr)
        resolve_target_for_sampling(s, *current_target, false);

    if (executed_batches == 0u) {
        hr = s.list->Close();
        if (SUCCEEDED(hr)) {
            ID3D12CommandList *upload_lists[]{s.list.Get()};
            s.queue->ExecuteCommandLists(1u, upload_lists);
            finish_texture_uploads(s, true);
            frame.fence_value = s.next_fence++;
            hr = s.queue->Signal(s.fence.Get(), frame.fence_value);
            if (FAILED(hr)) {
                runtime_log_error("dx12 ge", hr_text(hr, "ID3D12CommandQueue::Signal(upload-only)"));
                stop_backend_submissions(s);
            }
            s.frame_cursor = (s.frame_cursor + 1u) % kFrameCount;
        } else {
            finish_texture_uploads(s, false);
            runtime_log_error("dx12 ge", hr_text(hr, "CommandList::Close(upload-only)"));
        }
        clear_accumulation(s);
        ++s.frame_epoch;
        return previous_readback_ready;
    }

    display_target = find_framebuffer_target(s, s.display_framebuffer);
    const bool display_ready = touched_display && display_target != nullptr && display_target->color;
    if (!scene_end && !s.temporal.resolve_pipeline && s.temporal.diagnostic &&
        display_ready && s.temporal.pipeline && cloud_camera)
        temporal_readback = record_temporal_inputs(s, *cloud_camera, {});
    if (!display_ready) {
        ++s.report.frames_without_displayed_target;
        if (++s.missed_display_intervals > 4u) {
            s.direct_present_ok = false;
            s.presented_framebuffer = 0u;
        }
    }

    if (async_copy && display_ready && s.pending_readback_fence != 0u) ++s.busy_readback_intervals;
    const bool request_readback = readback && display_ready && s.pending_readback_fence == 0u;
    const bool frame_readback = request_readback &&
        ensure_frame_readback(s, error, display_target->width, display_target->height);
    if (request_readback && !frame_readback) {
        runtime_log_error("dx12 ge readback", error);
        error.clear();
    }
    if (frame_readback) {
        transition(s.list.Get(), display_target->color.Get(), display_target->color_state,
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        display_target->color_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = display_target->color.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = s.readback_buffer.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = s.readback_footprint;
        s.list->CopyTextureRegion(&dst, 0u, 0u, 0u, &src, nullptr);
        transition(s.list.Get(), display_target->color.Get(), display_target->color_state,
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        display_target->color_state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }

    bool recorded_present = false;
    if (direct_possible && display_ready) {
        std::string present_error;
        recorded_present = record_direct_present(s, *display_target, present_error);
        if (!recorded_present && !present_error.empty())
            runtime_log_error("dx12 ge direct present", present_error);
    }
    const bool xefg_tagged = recorded_present && s.xefg.proxy_active && tag_xefg_present(s);
    if (recorded_present && s.xefg.proxy_active) s.xefg.begin(s.xefg.context);
    bool dlss_fg_evaluated = false;
    const bool dlss_fg_active = recorded_present && s.dlss_fg.requested && s.dlss_fg.context &&
        s.dlss_fg.real_backbuffer && s.dlss_fg.interp_backbuffer && s.dlss_fg.disable_flag;
    if (dlss_fg_active && s.xefg.composite_ready) {
        Dx12DlssFgFrame fg_frame{};
        fg_frame.backbuffer = s.dlss_fg.real_backbuffer.Get();
        fg_frame.hudless = s.xefg.color.image.Get();
        fg_frame.depth = s.xefg.depth.image.Get();
        fg_frame.motion = s.xefg.motion.image.Get();
        fg_frame.output_interpolated = s.dlss_fg.interp_backbuffer.Get();
        fg_frame.output_disable_flag = s.dlss_fg.disable_flag.Get();
        fg_frame.swap_width = s.swap_width;
        fg_frame.swap_height = s.swap_height;
        fg_frame.render_width = s.xefg.depth.width;
        fg_frame.render_height = s.xefg.depth.height;
        fg_frame.backbuffer_format = static_cast<unsigned>(kColorFormat);
        fg_frame.subrect_x = static_cast<unsigned>(std::max(0, s.xefg.region.x));
        fg_frame.subrect_y = static_cast<unsigned>(std::max(0, s.xefg.region.y));
        fg_frame.subrect_w = static_cast<unsigned>(std::max(1, s.xefg.region.width));
        fg_frame.subrect_h = static_cast<unsigned>(std::max(1, s.xefg.region.height));
        std::copy(s.xefg.input_projection.begin(), s.xefg.input_projection.end(), fg_frame.camera_view_to_clip);
        GeTemporalMatrix inv_proj{};
        if (ge_temporal_inverse(s.xefg.input_projection, inv_proj))
            std::copy(inv_proj.begin(), inv_proj.end(), fg_frame.clip_to_camera_view);
        const auto &p = s.xefg.input_projection;
        const float first = std::abs(p[14] / (-p[11] - p[10]));
        const float second = std::abs(p[14] / (p[11] - p[10]));
        fg_frame.camera_near = std::clamp(std::min(first, second), 0.01f, 10.0f);
        fg_frame.camera_far = std::clamp(std::max(first, second), fg_frame.camera_near + 1.0f, 10000.0f);
        fg_frame.camera_fov = std::abs(p[5]) > 1e-4f ? 2.0f * std::atan(1.0f / std::abs(p[5])) : 1.0f;
        fg_frame.camera_aspect = static_cast<float>(fg_frame.subrect_w) / static_cast<float>(std::max(1u, fg_frame.subrect_h));
        fg_frame.camera_pos[0] = s.xefg.camera.camera_position[0];
        fg_frame.camera_pos[1] = s.xefg.camera.camera_position[1];
        fg_frame.camera_pos[2] = s.xefg.camera.camera_position[2];
        fg_frame.camera_right[0] = s.xefg.camera.view[0];
        fg_frame.camera_right[1] = s.xefg.camera.view[3];
        fg_frame.camera_right[2] = s.xefg.camera.view[6];
        fg_frame.camera_up[0] = s.xefg.camera.view[1];
        fg_frame.camera_up[1] = s.xefg.camera.view[4];
        fg_frame.camera_up[2] = s.xefg.camera.view[7];
        fg_frame.camera_fwd[0] = s.xefg.camera.view[2];
        fg_frame.camera_fwd[1] = s.xefg.camera.view[5];
        fg_frame.camera_fwd[2] = s.xefg.camera.view[8];
        fg_frame.jitter_x = s.xefg.input_jitter[0];
        fg_frame.jitter_y = s.xefg.input_jitter[1];
        fg_frame.mvec_scale_x = 1.0f / static_cast<float>(std::max(1u, fg_frame.render_width));
        fg_frame.mvec_scale_y = 1.0f / static_cast<float>(std::max(1u, fg_frame.render_height));
        fg_frame.frame_id = s.dlss_fg.frame_id++;
        fg_frame.reset = s.xefg.reset_inputs || s.dlss_fg.last_tagged_world == 0u ||
            s.xefg.input_world - s.dlss_fg.last_tagged_world > 2u;
        dlss_fg_evaluated = s.dlss_fg.evaluate(s.dlss_fg.context, s.list.Get(), &fg_frame);
        if (dlss_fg_evaluated) s.dlss_fg.last_tagged_world = s.xefg.input_world;
    }
    if (dlss_fg_active) {
        ID3D12Resource *source_img = dlss_fg_evaluated ? s.dlss_fg.interp_backbuffer.Get()
                                                       : s.dlss_fg.real_backbuffer.Get();
        const D3D12_RESOURCE_STATES src_state = dlss_fg_evaluated
            ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        ID3D12Resource *backbuffer = s.backbuffers[s.swapchain->GetCurrentBackBufferIndex()].Get();
        transition(s.list.Get(), source_img, src_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(s.list.Get(), backbuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
        s.list->CopyResource(backbuffer, source_img);
        transition(s.list.Get(), backbuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
        transition(s.list.Get(), source_img, D3D12_RESOURCE_STATE_COPY_SOURCE, src_state);
    }

    if (time_gpu_execution) {
        s.list->EndQuery(frame.gpu_timestamp_queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 1u);
        s.list->ResolveQueryData(frame.gpu_timestamp_queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                 0u, kGpuTimestampCount, frame.gpu_timestamp_readback.Get(), 0u);
    }
    hr = s.list->Close();
    if (FAILED(hr)) {
        finish_texture_uploads(s, false);
        runtime_log_error("dx12 ge", hr_text(hr, "CommandList::Close"));
        clear_accumulation(s);
        return false;
    }
    ID3D12CommandList *lists[]{s.list.Get()};
    {
        const Dx12PerfScope submit(s.report.perf_queue_submit_calls, s.report.perf_queue_submit_ns);
        s.queue->ExecuteCommandLists(1u, lists);
    }
    finish_texture_uploads(s, true);
    s.report.dx12_vertex_upload_bytes += vertex_bytes + packed_bytes + raw_model_bytes;
    s.report.dx12_index_upload_bytes += index_bytes;

    bool presented = false;
    if (recorded_present && s.swapchain) {
        if (s.xefg.proxy_active && !s.xefg.before_present(s.xefg.context, xefg_tagged))
            (void)s.xefg.before_present(s.xefg.context, false);
        const Dx12PerfScope present(s.report.perf_queue_present_calls, s.report.perf_queue_present_ns);
        const bool nonblocking = s.nonblocking_present && !s.xefg.proxy_active && !frame_readback;
        UINT flags = s.swapchain_tearing ? DXGI_PRESENT_ALLOW_TEARING : 0u;
        if (nonblocking) flags |= DXGI_PRESENT_DO_NOT_WAIT;
        hr = s.swapchain->Present(0u, flags);
        if (dlss_fg_active && dlss_fg_evaluated && SUCCEEDED(hr)) {
            if (wait_for_fence(s, s.dlss_fg.copy_fence_value, error) &&
                SUCCEEDED(s.texture_allocator->Reset()) &&
                SUCCEEDED(s.texture_list->Reset(s.texture_allocator.Get(), nullptr))) {
                ID3D12Resource *real_src = s.dlss_fg.real_backbuffer.Get();
                ID3D12Resource *next_bb = s.backbuffers[s.swapchain->GetCurrentBackBufferIndex()].Get();
                transition(s.texture_list.Get(), real_src,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
                transition(s.texture_list.Get(), next_bb,
                           D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
                s.texture_list->CopyResource(next_bb, real_src);
                transition(s.texture_list.Get(), next_bb,
                           D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
                transition(s.texture_list.Get(), real_src,
                           D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                if (SUCCEEDED(s.texture_list->Close())) {
                    ID3D12CommandList *copy_lists[]{s.texture_list.Get()};
                    s.queue->ExecuteCommandLists(1u, copy_lists);
                    s.dlss_fg.copy_fence_value = s.next_fence++;
                    (void)s.queue->Signal(s.fence.Get(), s.dlss_fg.copy_fence_value);
                    hr = s.swapchain->Present(0u, flags);
                    if (SUCCEEDED(hr)) {
                        const auto previous = s.report.generated_frames;
                        ++s.report.generated_frames;
                        if (previous == 0 || previous / 120u != s.report.generated_frames / 120u)
                            runtime_log_line("dx12 DLSS-FG generated=" + std::to_string(s.report.generated_frames));
                    }
                }
            }
        }
        if (s.xefg.proxy_active) {
            const auto status = s.xefg.after_present(s.xefg.context);
            s.xefg.last_present = std::chrono::steady_clock::now();
            if (SUCCEEDED(hr) && status.enabled && status.presented > 1u && status.result == 0) {
                const auto previous = s.report.generated_frames;
                s.report.generated_frames += status.presented - 1u;
                if (previous == 0 || previous / 120u != s.report.generated_frames / 120u)
                    runtime_log_line("dx12 XeSS-FG generated=" + std::to_string(s.report.generated_frames) +
                        " presented=" + std::to_string(status.presented));
            }
        }
        if (hr == S_OK) ++s.report.dx12_present_accepted;
        if (nonblocking && hr == DXGI_ERROR_WAS_STILL_DRAWING) {
            // Keep the previous swapchain image. The submitted commands still need their fence.
            ++s.report.dx12_present_busy;
        } else if (hr == S_OK || (!nonblocking && SUCCEEDED(hr))) {
            presented = true;
            s.direct_present_ok = true;
            s.presented_framebuffer = s.display_framebuffer;
            s.missed_display_intervals = 0u;
            s.report.gpu_frame_presented_to_window = true;
        } else if (FAILED(hr)) {
            runtime_log_error("dx12 ge present", hr_text(hr, "IDXGISwapChain::Present"));
            s.direct_present_ok = false;
            s.presented_framebuffer = 0u;
        }
    }

    frame.fence_value = s.next_fence++;
    hr = s.queue->Signal(s.fence.Get(), frame.fence_value);
    if (FAILED(hr)) {
        runtime_log_error("dx12 ge", hr_text(hr, "ID3D12CommandQueue::Signal(frame)"));
        stop_backend_submissions(s);
        clear_accumulation(s);
        return false;
    }
    if (time_gpu_execution) {
        frame.gpu_timestamp_vblank = vblank;
        frame.gpu_timestamp_pending = true;
    }

    bool copied_now = false;
    if (frame_readback) {
        if (async_copy) {
            s.pending_readback_fence = frame.fence_value;
            s.pending_readback_vblank = vblank;
            s.pending_readback_target = s.display_framebuffer;
        } else if (!wait_for_fence(s, frame.fence_value, error)) {
            runtime_log_error("dx12 ge readback wait", error);
        } else {
            copied_now = publish_completed_readback(s);
        }
    }

    if (temporal_readback) log_temporal_probe(s, frame.fence_value);

    if (display_ready && display_upscaled) {
        const auto count = ++s.temporal.upscale_composed_frames;
        if (count == 1 || count % 120 == 0)
            runtime_log_line(std::string("dx12 ") + s.temporal.upscaler_name() +
                " composed frame=" + std::to_string(count) +
                " display=" + std::to_string(display_target->width) + "x" +
                std::to_string(display_target->height) + " presented=" + std::to_string(presented));
    }
    if (display_ready && (presented || copied_now || !readback)) {
        s.report.presentation_width = display_target->width;
        s.report.presentation_height = display_target->height;
    }
    ++s.report.game_frames;
    ++s.report.transfer_submissions;
    s.report.transfer_bytes += bytes;
    if (presented || copied_now || !readback) {
        s.report.game_frame_vblank = vblank;
        s.report.game_frame_readback_bytes = copied_now ? game_frame_readback(s).size() : 0u;
        s.report.presented_framebuffer_target = display_ready ? s.display_framebuffer : 0u;
    }
    const bool output_ready = presented || copied_now || previous_readback_ready;
    s.report.release_candidate_ready = s.enabled && output_ready && s.report.transfer_self_test_passed &&
        s.report.offscreen_self_test_passed && s.report.texture_descriptor_layout_created &&
        s.report.depth_attachment_active && s.report.alpha_test_shader_active &&
        s.report.observed_blend_modes_pipeline_active && s.report.fog_shader_active;
    s.report.swapchain_active = s.swapchain != nullptr;
    clear_accumulation(s);
    s.frame_cursor = (s.frame_cursor + 1u) % kFrameCount;
    ++s.frame_epoch;
    return output_ready;
}

bool ge_gpu_backend_copy_game_frame_rgba(std::span<std::byte> destination) noexcept {
    const auto source = game_frame_readback(state());
    if (source.empty() || destination.size() < source.size()) return false;
    std::memcpy(destination.data(), source.data(), source.size());
    return true;
}

bool ge_gpu_backend_presents_directly() noexcept {
    const Dx12GeState &s = state();
    return s.enabled && s.swapchain != nullptr && s.direct_present_ok;
}
std::uint32_t ge_gpu_backend_owned_framebuffer() noexcept {
    const Dx12GeState &s = state();
    return s.enabled && s.swapchain != nullptr && s.direct_present_ok
        ? s.presented_framebuffer : 0u;
}
std::uint32_t ge_gpu_backend_display_framebuffer() noexcept { return state().display_framebuffer; }
std::span<const std::byte> ge_gpu_backend_game_frame_rgba() noexcept {
    return game_frame_readback(state());
}
std::span<const std::byte> ge_gpu_backend_interpolated_frame_rgba() noexcept { return {}; }
bool ge_gpu_backend_copy_offscreen_rgba(std::span<std::byte> destination) noexcept {
    return ge_gpu_backend_copy_game_frame_rgba(destination);
}
void ge_gpu_backend_mark_window_presented() noexcept { state().report.gpu_frame_presented_to_window = true; }
GeGpuBackendReport ge_gpu_backend_report() { return state().report; }

bool ge_gpu_backend_reconfigure(std::string &error) {
    auto &s = state();
    const auto &config = vcs_configuration();
    if (!s.enabled || !s.device || config.rendering.backend != RenderingBackend::DirectX12 ||
        !config.rendering.dx12_ge_color || config.rendering.dx12_window_copy != s.use_window_copy)
        return false;
    const bool fg_wanted = config.rendering.frame_generation && config.rendering.fsr1 == Fsr1Quality::Off;
    const bool wants_dlss = s.report.dlss_available && config.rendering.dlss != DlssQuality::Off;
    const bool wants_fsr_temporal = !wants_dlss && s.report.fsr_temporal_available &&
        config.rendering.fsr_temporal != Fsr1Quality::Off;
    const bool wants_temporal = s.temporal.diagnostic || wants_dlss || wants_fsr_temporal || fg_wanted;
    if (s.sample_count != 1u && wants_temporal) return false;
    if (config.rendering.depth_precision != s.depth_bits) return false;
    if (!wants_temporal && config.rendering.msaa != s.sample_count) return false;
    if (config.rendering.fsr1 != Fsr1Quality::Off && (!s.fsr_easu_pipeline || !s.fsr_rcas_pipeline))
        return false;
    if (!wait_for_gpu(s, error)) return false;

    const auto recycle_cloud = [&](CloudRenderTarget &target) {
        recycle_target_srv_idle(s, target.srv_index);
        target.image.Reset();
        target.rtv_index = 0u;
        target.width = target.height = 0u;
        target.state = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    };
    const auto recycle_fb = [&](Dx12FramebufferTarget &target) {
        recycle_target_srv_idle(s, target.srv_index);
        recycle_target_srv_idle(s, target.feedback_srv_index);
        recycle_target_srv_idle(s, target.depth_srv_index);
        target = {};
    };
    for (auto &[address, target] : s.frame_targets) recycle_fb(target);
    s.frame_targets.clear();
    s.known_frame_targets.clear();
    s.last_registered_framebuffer_target = 0xFFFFFFFFu;
    recycle_fb(s.temporal.composed_world);
    recycle_cloud(s.temporal.motion);
    recycle_cloud(s.temporal.depth);
    recycle_target_srv_idle(s, s.temporal.upscale_output_srv);
    s.temporal.upscale_output.Reset();
    s.temporal.upscale_probe.Reset();
    s.temporal.probe.Reset();
    recycle_cloud(s.fsr_easu_target);
    recycle_cloud(s.xefg.scene_color);
    recycle_cloud(s.xefg.motion);
    recycle_cloud(s.xefg.depth);
    recycle_cloud(s.xefg.color);
    s.xefg.composite_ready = false;
    s.xefg.world_epoch = 0u;
    s.xefg.last_tagged_world = 0u;
    s.xefg.input_world = 0u;
    s.dlss_fg.real_backbuffer.Reset();
    s.dlss_fg.real_rtv_index = 0u;
    s.dlss_fg.real_width = s.dlss_fg.real_height = 0u;
    s.dlss_fg.interp_backbuffer.Reset();
    s.dlss_fg.interp_width = s.dlss_fg.interp_height = 0u;
    s.dlss_fg.disable_flag.Reset();
    s.dlss_fg.last_tagged_world = 0u;
    for (auto &target : s.cloud_history) recycle_cloud(target);
    recycle_cloud(s.cloud_march);
    s.cloud_history_index = 0u;
    s.cloud_history_valid = false;
    s.next_rtv = 0u;
    s.next_dsv = 0u;
    s.temporal.epoch = 0u;
    s.temporal.upscale_frames = 0u;
    s.temporal.upscale_composed_frames = 0u;
    s.temporal.scene_frames = 0u;
    s.report.dlss_active = false;
    s.report.fsr_temporal_active = false;
    s.report.dx12_native_framebuffer_targets = 0u;
    s.report.framebuffer_targets_observed = 0u;

    auto &temporal = s.temporal;
    temporal.dlss_quality = wants_dlss ? config.rendering.dlss : DlssQuality::Off;
    temporal.fsr_quality = wants_fsr_temporal ? config.rendering.fsr_temporal : Fsr1Quality::Off;
    if (temporal.dlss_context && temporal.dlss_release_feature)
        temporal.dlss_release_feature(temporal.dlss_context);
    if (temporal.dlss_quality != DlssQuality::Off && !temporal.dlss_context &&
        !initialize_dx12_dlss(s, error)) {
        runtime_log_error("dx12 DLSS", error);
        temporal.dlss_quality = DlssQuality::Off;
        s.report.dlss_available = false;
    }

    InternalResolutionDimensions internal{}, dims{};
    compute_dx12_render_dimensions(s, config, internal, dims);
    if (temporal.fsr_quality != Fsr1Quality::Off) {
        if (temporal.fsr.initialize(s.device.Get(), s.target_width, s.target_height,
            temporal.upscale_output_width, temporal.upscale_output_height, error)) {
            runtime_log_line(std::string("dx12 FSR provider: ") + temporal.fsr.version());
        } else {
            runtime_log_error("dx12 FSR temporal", error);
            temporal.fsr_quality = Fsr1Quality::Off;
            s.report.fsr_temporal_available = false;
            compute_dx12_render_dimensions(s, config, internal, dims);
        }
    }
    temporal.enabled = temporal.diagnostic || temporal.reconstructing() || fg_wanted;
    if (!ensure_cloud_targets(s, error)) return false;
    if (temporal.enabled && !ensure_temporal_pipeline(s, error)) return false;
    if (temporal.pipeline && !create_temporal_targets(s, error)) return false;
    if (temporal.pipeline && (temporal.reconstructing() || (temporal.diagnostic && temporal.dlss_context)) &&
        !create_upscale_targets(s, error)) return false;

    if (!configure_frame_generation(s, fg_wanted, error)) return false;
    s.report.offscreen_width = s.target_width;
    s.report.offscreen_height = s.target_height;
    if (s.display_framebuffer != 0u && !ensure_framebuffer_target(s, s.display_framebuffer, error))
        return false;
    runtime_log_line("dx12 ge reconfigured target=" + std::to_string(s.target_width) + "x" +
        std::to_string(s.target_height) + " upscale_out=" + std::to_string(temporal.upscale_output_width) + "x" +
        std::to_string(temporal.upscale_output_height) + " textures_kept=" + std::to_string(s.textures.size()));
    return true;
}

bool ge_gpu_backend_set_frame_generation(bool enabled, std::string &error) {
    auto &s = state();
    if (enabled && s.use_window_copy) {
        error = "A geração de quadros requer a apresentação direta no DirectX 12.";
        return false;
    }
    if (enabled && (!s.enabled || !s.report.frame_generation_available)) {
        error = "A geração de quadros não está disponível neste adaptador.";
        return false;
    }
    if (enabled == (s.xefg.requested || s.dlss_fg.requested)) return true;
    if (!configure_frame_generation(s, enabled, error)) return false;
    if (enabled && !s.report.frame_generation_available) {
        error = "Não foi possível inicializar a geração de quadros neste adaptador.";
        return false;
    }
    return true;
}

#else

namespace {
struct Dx12StubState { GeGpuBackendReport report{}; std::uint32_t display_framebuffer{}; };
Dx12StubState &state() { static Dx12StubState s; return s; }
}
bool initialize_ge_gpu_backend(std::string &error) {
    auto &s = state(); s = {};
    s.report.requested = vcs_configuration().rendering.backend == RenderingBackend::Software
        ? GeGpuBackendKind::Software : GeGpuBackendKind::DirectX12;
    s.report.active = GeGpuBackendKind::Software;
    s.report.message = s.report.requested == GeGpuBackendKind::Software
        ? "Software PSP GE rasterizer"
        : "DirectX 12 is unavailable on this platform; using software PSP GE rasterizer";
    error.clear(); return true;
}
void shutdown_ge_gpu_backend() noexcept { state() = {}; }
void shutdown_ge_gpu_backend_for_exit() noexcept { shutdown_ge_gpu_backend(); }
bool ge_gpu_backend_active() noexcept { return false; }
bool ge_gpu_backend_transfer_ready() noexcept { return false; }
bool ge_gpu_backend_graphics_ready() noexcept { return false; }
void ge_gpu_backend_record_draw(const GeGpuDrawDescriptor &) noexcept {}
void ge_gpu_backend_observe_camera(const std::array<float, 12> &,
                                   const std::array<float, 16> &,
                                   const std::array<float, 6> &,
                                   const std::array<float, 3> &,
                                   const GeGpuDrawDescriptor &,
                                   std::uint32_t, const std::array<float, 2> &) noexcept {}
bool ge_gpu_backend_stage_vertices(const GeGpuDrawDescriptor &, std::span<const GeGpuVertex>) noexcept { return false; }
bool ge_gpu_backend_texture_needed(const GeGpuDrawDescriptor &) noexcept { return false; }
void ge_gpu_backend_prepare_texture_keys(GeGpuDrawDescriptor &) noexcept {}
bool ge_gpu_backend_texture_signature_needed(const GeGpuDrawDescriptor &) noexcept { return false; }
bool ge_gpu_backend_is_framebuffer_feedback_texture(const GeGpuDrawDescriptor &) noexcept { return false; }
GeGpuWidescreenHud ge_gpu_backend_widescreen_hud(const GeGpuDrawDescriptor &) noexcept { return {}; }
void ge_gpu_backend_note_through_extent(const GeGpuDrawDescriptor &, float, float) noexcept {}
bool ge_gpu_backend_adopt_shared_texture(const GeGpuDrawDescriptor &) noexcept { return false; }
bool ge_gpu_backend_try_texture_replacement(std::size_t) noexcept { return true; }
std::uint64_t ge_gpu_backend_pending_texture_replacement(const GeGpuDrawDescriptor &) noexcept { return 0; }
bool ge_gpu_backend_retry_texture_replacement(const GeGpuDrawDescriptor &, std::uint64_t) noexcept { return false; }
bool ge_gpu_backend_texture_available(const GeGpuDrawDescriptor &) noexcept { return false; }
bool ge_gpu_backend_upload_decoded_texture(const GeGpuDrawDescriptor &, std::uint32_t, std::uint32_t, std::span<const std::byte>) noexcept { return false; }
bool ge_gpu_backend_upload_decoded_texture_chain(const GeGpuDrawDescriptor &, std::span<const GeGpuDecodedMipLevel>) noexcept { return false; }
bool ge_gpu_backend_upload_decoded_texture_chain_packed(const GeGpuDrawDescriptor &, std::uint32_t, std::uint32_t, std::uint32_t, std::vector<std::byte>) noexcept { return false; }
bool ge_gpu_backend_copy_last_texture_rgba(std::span<std::byte>) noexcept { return false; }
void ge_gpu_backend_accumulate_color_triangles(const GeGpuDrawDescriptor &, std::span<const GeGpuVertex>) noexcept {}
void ge_gpu_backend_accumulate_hardware_triangles(const GeGpuDrawDescriptor &, const GeGpuHardwareTransform &, std::span<const GeGpuVertex>, std::span<const std::uint32_t>) noexcept {}
bool ge_gpu_backend_accumulate_hardware_packed_0115(const GeGpuDrawDescriptor &, const GeGpuHardwareTransform &, std::span<const std::byte>, std::uint32_t, std::span<const std::uint32_t>) noexcept { return false; }
void ge_gpu_backend_set_native_window(void *) noexcept {}
void ge_gpu_backend_set_display_framebuffer(std::uint32_t address) noexcept { state().display_framebuffer = address & 0x001FFFF0u; }
bool ge_gpu_backend_finish_color_frame(std::uint64_t) noexcept { return false; }
bool ge_gpu_backend_copy_game_frame_rgba(std::span<std::byte>) noexcept { return false; }
bool ge_gpu_backend_presents_directly() noexcept { return false; }
std::uint32_t ge_gpu_backend_owned_framebuffer() noexcept { return 0u; }
std::uint32_t ge_gpu_backend_display_framebuffer() noexcept { return state().display_framebuffer; }
std::span<const std::byte> ge_gpu_backend_game_frame_rgba() noexcept { return {}; }
std::span<const std::byte> ge_gpu_backend_interpolated_frame_rgba() noexcept { return {}; }
bool ge_gpu_backend_copy_offscreen_rgba(std::span<std::byte>) noexcept { return false; }
void ge_gpu_backend_mark_window_presented() noexcept {}
GeGpuBackendReport ge_gpu_backend_report() { return state().report; }

bool ge_gpu_backend_reconfigure(std::string &) { return false; }

bool ge_gpu_backend_set_frame_generation(bool enabled, std::string &error) {
    if (enabled) error = "Geração de quadros indisponível neste renderizador.";
    return !enabled;
}

bool ge_gpu_backend_raw_model_supported() noexcept { return false; }
bool ge_gpu_backend_accumulate_raw_model(const GeGpuDrawDescriptor &,
    const GeGpuHardwareTransform &, const GeGpuModelState &, std::span<const std::byte>,
    std::uint32_t, std::span<const std::uint32_t>) noexcept { return false; }
#endif

const char *ge_gpu_backend_name(GeGpuBackendKind kind) noexcept {
    switch (kind) {
    case GeGpuBackendKind::Software: return "software";
    case GeGpuBackendKind::DirectX12: return "directx12";
    }
    return "unknown";
}

} // namespace vcs
