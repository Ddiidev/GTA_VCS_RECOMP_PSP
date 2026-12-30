// Vulkan PSP GE backend for Linux and macOS/MoltenVK.
// The shaders and GE state translation follow this project's DX12 backend.
// GPU render targets persist across frames, including framebuffer feedback.
// The final RGBA frame is read back once for the existing SDL presentation host.
#include "ge_gpu_backend.hpp"
#include "ge_temporal_math.hpp"
#include "vcs_config.hpp"
#include "vulkan_dlss.hpp"
#include "vulkan_fsr.hpp"
#include <vulkan/vulkan.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <dxgi1_4.h>
#include <wrl/client.h>
#endif

// glslang's generated headers use uint32_t without including its definition.
#include <stdint.h>
#include "ge_frag_spv.hpp"
#include "ge_vert_spv.hpp"
#include "ge_packed_vert_spv.hpp"
#include "ge_model_vert_spv.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <fstream>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "vulkan_adapters.hpp"
#include "ge_post_spv.hpp"
#include "ge_motion_spv.hpp"
#include "ge_fg_flow_spv.hpp"
#include "ge_fg_interpolate_spv.hpp"

namespace vcs {
namespace {
constexpr VkFormat kColor = VK_FORMAT_R8G8B8A8_UNORM;
constexpr VkFormat kDepth = VK_FORMAT_D32_SFLOAT;
constexpr VkDeviceSize kArenaBytes = 64u * 1024u * 1024u;
constexpr std::size_t kHdBytesPerFrame = 8u * 1024u * 1024u;
constexpr unsigned kHdImagesPerFrame = 6;
constexpr auto kHdPromotionWindow = std::chrono::milliseconds(2);
constexpr std::uint32_t address_mask = 0x001FFFF0u;
void check(VkResult r, const char *operation) {
    if (r != VK_SUCCESS)
        throw std::runtime_error(std::string(operation) + " failed: " + std::to_string(r));
}
std::uint64_t mix(std::uint64_t h, std::uint64_t v) {
    return h ^ (v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2));
}
std::uint64_t texture_key(const GeGpuDrawDescriptor &d) {
    if (d.texture_cache_key_hint)
        return d.texture_cache_key_hint;
    std::uint64_t h = 0xcbf29ce484222325ull;
    auto add = [&](std::uint64_t n) { h = mix(h, n); };
    add(d.texture_address);
    add(d.texture_format);
    add(d.texture_buffer_width);
    add(d.texture_width);
    add(d.texture_height);
    add(d.texture_swizzled);
    add(d.clut_address);
    add(d.clut_format);
    add(d.clut_shift);
    add(d.clut_mask);
    add(d.clut_start);
    add(d.clut_checksum);
    add(d.texture_mipmap_enabled);
    add(d.texture_max_level);
    for (unsigned i = 0; i < 8; ++i) {
        add(d.texture_level_addresses[i]);
        add(d.texture_level_buffer_widths[i]);
        add(d.texture_level_widths[i]);
        add(d.texture_level_heights[i]);
    }
    add(d.texture_min_linear);
    add(d.texture_mag_linear);
    add(d.texture_mipmap_linear);
    add(d.texture_level_mode);
    add(std::uint32_t(d.texture_level_offset16));
    add(d.texture_selected_level);
    add(d.texture_clamp_u);
    add(d.texture_clamp_v);
    return h ? h : 1;
}
std::uint64_t image_key(GeGpuDrawDescriptor d) {
    d.texture_cache_key_hint = 0;
    d.texture_image_key_hint = 0;
    d.texture_min_linear = d.texture_mag_linear = d.texture_mipmap_linear = false;
    d.texture_level_mode = 0;
    d.texture_level_offset16 = 0;
    d.texture_selected_level = 0;
    d.texture_clamp_u = d.texture_clamp_v = false;
    return texture_key(d);
}
constexpr VkDeviceSize kTextureMemoryPageBytes = 4u * 1024u * 1024u;
constexpr std::size_t kMaxTextureMemoryPages = 32u;
constexpr unsigned kMaxTextureMipLevels = 15u;

struct TextureMemoryPage {
    struct FreeRange { VkDeviceSize begin, end; };
    VkDevice device{};
    VkDeviceMemory memory{};
    std::uint32_t memory_type{};
    VkDeviceSize cursor{};
    VkDeviceSize live_bytes{};
    std::vector<FreeRange> free_ranges;

    void release_range(VkDeviceSize offset, VkDeviceSize size) noexcept {
        if (free_ranges.capacity() == 0 || size == 0) return;
        auto next = std::lower_bound(free_ranges.begin(), free_ranges.end(), offset,
            [](const FreeRange &range, VkDeviceSize begin) { return range.begin < begin; });
        const auto end = offset + size;
        if (next != free_ranges.begin() && (next - 1)->end == offset) {
            (next - 1)->end = end;
            if (next != free_ranges.end() && next->begin == end) {
                (next - 1)->end = next->end;
                free_ranges.erase(next);
            }
        } else if (next != free_ranges.end() && next->begin == end) {
            next->begin = offset;
        } else if (free_ranges.size() < free_ranges.capacity()) {
            free_ranges.insert(next, {offset, end});
        }
    }

    ~TextureMemoryPage() {
        if (memory) vkFreeMemory(device, memory, nullptr);
    }
};

struct Image {
    VkDevice device{};
    VkDescriptorPool pool{};
    VkImage image{};
    VkDeviceMemory memory{};
    std::shared_ptr<TextureMemoryPage> memory_page;
    VkDeviceSize memory_page_offset{};
    VkImageView view{};
    VkImageLayout layout{VK_IMAGE_LAYOUT_UNDEFINED};
    VkFormat format{};
    std::uint32_t width{}, height{}, levels{1};
    bool depth{};
    bool retired{};
    VkDeviceSize allocated_bytes{};
    std::uint32_t cache_references{};
    std::uint64_t retained_epoch{};
    // Sampler aliases of the same PSP image must also retry its HD variant.
    std::uint64_t pending_replacement{};
    std::unordered_map<std::uint64_t, VkDescriptorSet> descriptors;
    ~Image() {
        for (auto [key, set] : descriptors)
            vkFreeDescriptorSets(device, pool, 1, &set);
        if (view)
            vkDestroyImageView(device, view, nullptr);
        if (image)
            vkDestroyImage(device, image, nullptr);
        if (memory_page) {
            memory_page->live_bytes -= allocated_bytes;
            memory_page->release_range(memory_page_offset, allocated_bytes);
        }
        if (memory)
            vkFreeMemory(device, memory, nullptr);
    }
};
struct Target {
    VkDevice device{};
    VkFramebuffer framebuffer{};
    std::shared_ptr<Image> color, depth, snapshot;
    std::uint32_t logical_width{480}, logical_height{272};
    std::uint32_t address{};
    std::uint64_t epoch{};
    std::uint64_t used_epoch{};
    bool rendered{};
    bool enhanced{};
    ~Target() {
        if (framebuffer)
            vkDestroyFramebuffer(device, framebuffer, nullptr);
    }
};
struct Texture {
    std::shared_ptr<Image> image;
    std::vector<std::byte> pending;
    std::uint32_t width{}, height{}, levels{1};
    std::uint64_t signature{}, checked_epoch{}, used_epoch{};
    std::uint64_t share_key{};
    std::uint64_t pending_replacement{}, retry_epoch{};
    bool replacement{};
    bool pending_queued{};
};
struct TextureLookup {std::uint64_t key{};Texture *texture{};};
struct Buffer {
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    std::byte *mapped{};
    VkDeviceSize size{};
};
struct Batch {
    GeGpuDrawDescriptor draw;
    GeGpuHardwareTransform transform{};
    std::uint32_t first{}, count{};
    std::uint32_t first_index{};
    VkPrimitiveTopology topology{VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    bool hardware{}, indexed{}, packed{}, raw{};
    std::uint32_t model_index{};
};
struct TemporalCamera {
    std::array<float, 12> view{};
    std::array<float, 16> projection{};
    std::array<float, 6> viewport{};
    std::array<float, 2> depth_viewport{};
    std::uint32_t target{};
    std::uint64_t weight{};
};
struct TemporalCapture {
    std::array<TemporalCamera, 16> cameras{};
    std::size_t camera_count{};
    TemporalCamera current_camera{}, previous_camera{};
    std::shared_ptr<Image> color, depth;
    Buffer probe;
    std::uint64_t pending_vblank{};
    bool enabled{}, pending{};
};
struct TemporalHistory {
    std::shared_ptr<Image> color, depth;
    GeTemporalMatrix world_to_clip{};
    std::array<float, 2> jitter{};
    std::uint64_t vblank{};
    std::uint32_t target{};
};
struct TemporalUpscaler {
    std::unique_ptr<VulkanDlss> sdk;
    std::unique_ptr<VulkanFsr> fsr;
    VkDescriptorSetLayout layout{};
    VkPipelineLayout pipeline_layout{};
    VkPipeline pipeline{};
    VkSampler sampler{};
    VkDescriptorSet descriptor{};
    std::shared_ptr<Image> motion, bias;
    std::unique_ptr<Target> scene;
    std::unordered_map<std::uint32_t, std::unique_ptr<Target>> compositions;
    TemporalHistory history;
    std::uint64_t frames{};
    std::uint64_t presented{};
    int preset{};
    bool requested{}, fsr_requested{}, active{};
};
struct FrameGeneration {
    VkDescriptorSetLayout layout{};
    VkPipelineLayout pipeline_layout{};
    VkPipeline estimate{}, interpolate{};
    VkSampler sampler{};
    VkDescriptorSet descriptors{};
    std::shared_ptr<Image> previous, flow, midpoint;
    Buffer readback;
    std::vector<std::byte> rgba;
    std::uint64_t previous_vblank{};
    bool requested{}, active{}, has_previous{}, pending{};
};
struct alignas(16) Uniform {
    std::array<float, 4> row0{}, row1{}, row2{}, row3{}, view_z{}, uv{}, fog{};
    std::array<std::uint32_t, 4> mode{};
    std::array<float, 4> color_mul{1, 1, 1, 1}, color_add{};
    std::array<std::uint32_t, 4> pixel{}, format{};
};
static_assert(sizeof(Uniform) == 192);
// Vulkan bindings persist across compatible render passes, but never across a
// command-pool reset. Keep this cache with the command buffer, not a framebuffer.
struct CommandState {
    VkPipeline pipeline{};
    VkViewport viewport{};
    VkRect2D scissor{};
    std::array<float, 4> blend{};
    VkDescriptorSet texture{};
    VkDeviceSize vertex_offset{};
    Uniform uniform{};
    std::uint32_t uniform_offset{};
    bool have_viewport{}, have_scissor{}, have_blend{}, have_vertex{}, have_uniform{};
};

struct State {
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkQueue queue{};
    VkPhysicalDeviceMemoryProperties memory_properties{};
#ifdef _WIN32
    Microsoft::WRL::ComPtr<IDXGIAdapter3> memory_adapter;
    UINT memory_node_index{};
    bool memory_diagnostic{};
#endif
    VkCommandPool commands{};
    VkCommandBuffer command{};
    VkFence fence{};
    VkQueryPool execution_queries{};
    bool timing_diagnostic{};
    std::uint64_t execution_timestamp_mask{};
    double execution_tick_ns{};
    std::optional<std::uint64_t> execution_vblank;
    VkRenderPass render_pass{};
    VkDescriptorPool descriptors{};
    VkDescriptorSetLayout texture_layout{}, uniform_layout{}, model_layout{};
    VkPipelineLayout pipeline_layout{};
    VkDescriptorSetLayout post_layout{};
    VkPipelineLayout post_pipeline_layout{};
    VkPipeline post_pipeline{};
    VkSampler post_sampler{};
    std::array<VkDescriptorSet, 3> post_sets{};
    std::shared_ptr<Image> post_aa, post_upscaled, post_sharpened;
    VkDescriptorSet uniform_set{}, model_set{};
    VkShaderModule vertex_shader{}, packed_vertex_shader{}, model_vertex_shader{}, fragment_shader{};
    VkDeviceSize uniform_alignment{256}, cursor{};
    Buffer arena, raw_buffer;
    std::array<Buffer, 2> readback;
    std::size_t write_readback_slot{};
    std::optional<std::size_t> published_readback_slot;
    VkDeviceSize max_raw_bytes{};
    bool raw_enabled{true};
    std::string raw_control_path;
    CommandState bound;
    bool cache_commands{true};
    std::unordered_map<std::uint64_t, VkPipeline> pipelines;
    std::unordered_map<std::uint64_t, VkSampler> samplers;
    std::unordered_map<std::uint32_t, std::unique_ptr<Target>> targets;
    std::unordered_map<std::uint64_t, Texture> textures;
    VkDeviceSize texture_memory_pool_max_image_bytes{};
    bool reuse_texture_page_ranges{};
    std::uint64_t texture_memory_range_reuses{};
    bool prefer_shared_texture_eviction{};
    std::size_t recycle_texture_object_limit{};
    bool defer_texture_release{};
    std::array<std::shared_ptr<Image>, 512> retired_textures;
    std::size_t retired_texture_head{};
    std::array<std::shared_ptr<TextureMemoryPage>, kMaxTextureMemoryPages> texture_memory_pages;
    std::size_t texture_memory_page_count{};
    std::uint64_t pooled_texture_images{}, texture_memory_page_resets{};
    std::uint64_t texture_pool_ineligible{}, texture_pool_full{}, texture_pool_failed{};
    VkDeviceSize texture_pool_bound_bytes{};
    std::array<TextureLookup,4096> texture_lookups{};
    std::vector<std::uint64_t> pending_texture_keys;
    VkDeviceSize cached_image_bytes{}, pending_texture_bytes{};
    bool async_hd{};
    unsigned hd_uploads{};
    std::size_t hd_bytes{};
    std::chrono::steady_clock::time_point first_hd_upload{};
    std::unordered_map<std::uint64_t, std::weak_ptr<Image>> shared_images;
    std::unordered_map<std::uint64_t, std::weak_ptr<Image>> shared_replacements;
    std::shared_ptr<Image> white;
    std::vector<GeGpuVertex> vertices;
    std::vector<std::byte> packed_vertices, raw_vertices;
    std::vector<GeGpuModelState> models;
    std::vector<std::uint32_t> indices;
    std::vector<Batch> batches;
    TemporalCapture temporal;
    TemporalUpscaler dlss;
    FrameGeneration generation;
    std::vector<std::shared_ptr<Image>> inflight_images;
    std::vector<std::byte> rgba, last_texture;
    std::uint32_t width{480}, height{272}, display{}, owned{}, queue_family{};
    std::uint32_t output_width{480}, output_height{272};
    bool fxaa{}, fsr{};
    std::uint64_t epoch{1};
    std::uint64_t packed_draws{}, packed_vertex_bytes{}, frame_raw_vertices{};
    std::uint32_t texture_cache_entries{4096};
    VkDeviceSize texture_cache_bytes{256u * 1024u * 1024u};
    float anisotropy{1.0f};
    std::chrono::steady_clock::time_point perf_started{};
    double assemble_ms{}, wait_ms{}, readback_ms{};
    bool async_readback{}, pending_submission{}, pending_frame{};
    std::uint64_t pending_vblank{};
    std::uint32_t pending_display{};
    bool enabled{}, in_pass{}, recording{}, validation{}, packed_supported{};
    bool performance_tuning{};
    Target *current{};
    GeGpuBackendReport report;
};
State &state() {
    static State s;
    return s;
}

// A descriptor visits validation, decode availability and drawing in turn.
// Reuse the map lookup, never the content validation result. unordered_map
// preserves element pointers on rehash; erase/clear explicitly invalidate them.
std::size_t texture_lookup_bucket(std::uint64_t key) {
    return (key * 0x9e3779b97f4a7c15ull) >> 52;
}
Texture *find_texture(std::uint64_t key) {
    auto &s=state();auto &cached=s.texture_lookups[texture_lookup_bucket(key)];
    if(cached.key==key) return cached.texture;
    const auto it=s.textures.find(key);
    cached={key,it==s.textures.end()?nullptr:&it->second};
    return cached.texture;
}
void remember_texture(std::uint64_t key,Texture &texture) {
    state().texture_lookups[texture_lookup_bucket(key)]={key,&texture};
}
std::uint32_t memory_type(std::uint32_t bits, VkMemoryPropertyFlags flags,
                          VkMemoryPropertyFlags preferred = 0) {
    const auto &m = state().memory_properties;
    for (const auto wanted : {flags | preferred, flags})
        for (std::uint32_t i = 0; i < m.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (m.memoryTypes[i].propertyFlags & wanted) == wanted)
                return i;
    throw std::runtime_error("No suitable Vulkan memory type");
}
void create_buffer(Buffer &b, VkDeviceSize size, VkBufferUsageFlags usage,
                   VkMemoryPropertyFlags preferred = 0) {
    auto &s = state();
    b.size = size;
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = size;
    ci.usage = usage;
    check(vkCreateBuffer(s.device, &ci, nullptr, &b.buffer), "vkCreateBuffer");
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(s.device, b.buffer, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                    preferred);
    check(vkAllocateMemory(s.device, &ai, nullptr, &b.memory), "vkAllocateMemory(buffer)");
    check(vkBindBufferMemory(s.device, b.buffer, b.memory, 0), "vkBindBufferMemory");
    void *ptr{};
    check(vkMapMemory(s.device, b.memory, 0, VK_WHOLE_SIZE, 0, &ptr), "vkMapMemory");
    b.mapped = static_cast<std::byte *>(ptr);
    if (preferred & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
        std::cerr << "[Vulkan memory] readback_cached="
                  << bool(s.memory_properties.memoryTypes[ai.memoryTypeIndex].propertyFlags &
                          VK_MEMORY_PROPERTY_HOST_CACHED_BIT) << '\n';
}
void destroy_buffer(Buffer &b) {
    auto &s = state();
    if (b.mapped)
        vkUnmapMemory(s.device, b.memory);
    if (b.buffer)
        vkDestroyBuffer(s.device, b.buffer, nullptr);
    if (b.memory)
        vkFreeMemory(s.device, b.memory, nullptr);
    b = {};
}
VkResult allocate_image_memory(State &s, const VkMemoryAllocateInfo &info, VkDeviceMemory &memory) {
    using Clock = std::chrono::steady_clock;
    const auto started = s.timing_diagnostic ? Clock::now() : Clock::time_point{};
    const auto result = vkAllocateMemory(s.device, &info, nullptr, &memory);
    if (s.timing_diagnostic) {
        s.report.perf_image_memory_allocate_ns +=
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started).count();
    }
    return result;
}

bool memory_exhausted(VkResult result) noexcept {
    return result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY;
}

bool bind_texture_page(Image &image, const std::shared_ptr<TextureMemoryPage> &page, VkDeviceSize offset) {
    image.memory_page = page;
    const auto result = vkBindImageMemory(image.device, image.image, page->memory, offset);
    if (memory_exhausted(result)) {
        // Retry with a fresh image and a smaller allocation after a pooled bind failure.
        vkDestroyImage(image.device, image.image, nullptr);
        image.image = VK_NULL_HANDLE;
        image.memory_page.reset();
        return false;
    }
    check(result, "vkBindImageMemory(texture page)");
    return true;
}

bool bind_pooled_texture(State &s, Image &image, const VkMemoryRequirements &requirements,
                         std::uint32_t memory_type_index) {
    if (requirements.size > s.texture_memory_pool_max_image_bytes ||
        requirements.alignment > kTextureMemoryPageBytes) {
        ++s.texture_pool_ineligible;
        return false;
    }

    for (const auto &page : std::span(s.texture_memory_pages).first(s.texture_memory_page_count)) {
        if (page->memory_type != memory_type_index) continue;
        const VkDeviceSize mask = requirements.alignment - 1u;
        VkDeviceSize offset = (page->cursor + mask) & ~mask;
        const bool reset = offset + requirements.size > kTextureMemoryPageBytes && page.use_count() == 1;
        // A live Image keeps its page referenced until the image is destroyed.
        if (reset) offset = 0;
        auto hole = page->free_ranges.end();
        if (offset + requirements.size > kTextureMemoryPageBytes) {
            hole = std::find_if(page->free_ranges.begin(), page->free_ranges.end(),
                [&](const TextureMemoryPage::FreeRange &range) {
                    return ((range.begin + mask) & ~mask) + requirements.size <= range.end;
                });
            if (hole == page->free_ranges.end()) continue;
            offset = (hole->begin + mask) & ~mask;
        }
        if (!bind_texture_page(image, page, offset)) {
            ++s.texture_pool_failed;
            return false;
        }
        image.memory_page_offset = offset;
        if (hole != page->free_ranges.end()) {
            // Drop the bounded alignment prefix and retain the reusable suffix.
            hole->begin = offset + requirements.size;
            if (hole->begin == hole->end) page->free_ranges.erase(hole);
            ++s.texture_memory_range_reuses;
        } else {
            page->cursor = offset + requirements.size;
            if (reset) {
                page->free_ranges.clear();
                ++s.texture_memory_page_resets;
            }
        }
        ++s.pooled_texture_images;
        s.texture_pool_bound_bytes += requirements.size;
        return true;
    }

    const auto reserved = s.texture_memory_page_count * kTextureMemoryPageBytes;
    if (s.texture_memory_page_count >= s.texture_memory_pages.size() ||
        reserved + kTextureMemoryPageBytes > s.texture_cache_bytes / 4u) {
        ++s.texture_pool_full;
        return false;
    }

    std::shared_ptr<TextureMemoryPage> page;
    try {
        page = std::make_shared<TextureMemoryPage>();
        if (s.reuse_texture_page_ranges) page->free_ranges.reserve(256u);
    } catch (const std::bad_alloc &) {
        ++s.texture_pool_failed;
        return false;
    }
    page->device = s.device;
    page->memory_type = memory_type_index;
    VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate.allocationSize = kTextureMemoryPageBytes;
    allocate.memoryTypeIndex = memory_type_index;
    VkDeviceMemory memory{};
    const auto result = allocate_image_memory(s, allocate, memory);
    if (memory_exhausted(result)) {
        ++s.texture_pool_failed;
        return false;
    }
    check(result, "vkAllocateMemory(texture page)");
    page->memory = memory;
    if (!bind_texture_page(image, page, 0)) {
        ++s.texture_pool_failed;
        return false;
    }
    page->cursor = requirements.size;
    s.texture_memory_pages[s.texture_memory_page_count++] = std::move(page);
    ++s.pooled_texture_images;
    s.texture_pool_bound_bytes += requirements.size;
    return true;
}

void drain_retired_textures(State &s, std::size_t minimum, bool enforce_cache_budget = false) {
    auto &count = s.report.vulkan_retired_texture_count;
    if (count == 0) return;
    using Clock = std::chrono::steady_clock;
    const auto started = s.timing_diagnostic ? Clock::now() : Clock::time_point{};
    while (count != 0 &&
           (minimum || (enforce_cache_budget && s.cached_image_bytes + s.pending_texture_bytes +
                           s.report.vulkan_retired_texture_bytes > s.texture_cache_bytes))) {
        auto &image = s.retired_textures[s.retired_texture_head];
        s.report.vulkan_retired_texture_bytes -= image->allocated_bytes;
        s.report.vulkan_retired_texture_descriptors -= image->descriptors.size();
        image.reset();
        s.retired_texture_head = (s.retired_texture_head + 1u) % s.retired_textures.size();
        --count;
        if (minimum) --minimum;
    }
    if (s.timing_diagnostic)
        s.report.perf_vulkan_retired_texture_drain_ns +=
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started).count();
}

std::shared_ptr<Image> create_image(std::uint32_t w, std::uint32_t h, std::uint32_t levels = 1,
                                    bool depth = false, bool render = false, bool storage = false,
                                    VkFormat format = VK_FORMAT_UNDEFINED, bool cached_texture = false,
                                    std::vector<std::shared_ptr<Image>> *recyclable = nullptr) {
    auto &s = state();
    auto i = std::make_shared<Image>();
    i->device = s.device;
    i->pool = s.descriptors;
    i->width = w;
    i->height = h;
    i->levels = levels;
    i->depth = depth;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    i->format = ci.format = format == VK_FORMAT_UNDEFINED ? (depth ? kDepth : kColor) : format;
    ci.extent = {w, h, 1};
    ci.mipLevels = levels;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ci.usage |= depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_SAMPLED_BIT;
    if (depth && s.dlss.active) ci.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if (render && !depth)
        ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (storage) ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    const auto release_spares = [recyclable](VkResult result) {
        if (!recyclable || recyclable->empty() ||
            (!memory_exhausted(result) && result != VK_ERROR_TOO_MANY_OBJECTS)) return false;
        recyclable->clear();
        return true;
    };
    const auto create_handle = [&](const char *operation) {
        auto result = vkCreateImage(s.device, &ci, nullptr, &i->image);
        if (release_spares(result))
            result = vkCreateImage(s.device, &ci, nullptr, &i->image);
        check(result, operation);
    };
    create_handle("vkCreateImage");
    const bool try_pool = s.texture_memory_pool_max_image_bytes != 0u && cached_texture;
    VkMemoryDedicatedRequirements dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
    VkMemoryRequirements requirements;
    if (try_pool) {
        VkImageMemoryRequirementsInfo2 info{VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2};
        info.image = i->image;
        VkMemoryRequirements2 result{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, &dedicated};
        vkGetImageMemoryRequirements2(s.device, &info, &result);
        requirements = result.memoryRequirements;
    } else {
        vkGetImageMemoryRequirements(s.device, i->image, &requirements);
    }
    const auto memory_type_index = memory_type(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (try_pool && dedicated.requiresDedicatedAllocation)
        ++s.texture_pool_ineligible;
    if (!try_pool || dedicated.requiresDedicatedAllocation || !bind_pooled_texture(s, *i, requirements, memory_type_index)) {
        if (!i->image)
            create_handle("vkCreateImage(dedicated retry)");
        VkMemoryDedicatedAllocateInfo dedicated_allocation{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicated_allocation.image = i->image;
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.pNext = dedicated.requiresDedicatedAllocation ? &dedicated_allocation : nullptr;
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = memory_type_index;
        auto allocation = allocate_image_memory(s, allocate, i->memory);
        const bool released_spares = release_spares(allocation);
        const bool retire_for_allocation = (memory_exhausted(allocation) || allocation == VK_ERROR_TOO_MANY_OBJECTS) &&
            s.report.vulkan_retired_texture_count != 0u;
        if (retire_for_allocation)
            drain_retired_textures(s, s.report.vulkan_retired_texture_count);
        if (released_spares || retire_for_allocation)
            allocation = allocate_image_memory(s, allocate, i->memory);
        check(allocation, "vkAllocateMemory(image)");
        check(vkBindImageMemory(s.device, i->image, i->memory, 0), "vkBindImageMemory");
    }
    i->allocated_bytes = requirements.size;
    if (i->memory_page)
        i->memory_page->live_bytes += i->allocated_bytes;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = i->image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = ci.format;
    vi.subresourceRange = {depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, levels,
                           0, 1};
    auto view_result = vkCreateImageView(s.device, &vi, nullptr, &i->view);
    if (release_spares(view_result))
        view_result = vkCreateImageView(s.device, &vi, nullptr, &i->view);
    check(view_result, "vkCreateImageView");
    return i;
}
void end_pass() {
    auto &s = state();
    if (s.in_pass) {
        vkCmdEndRenderPass(s.command);
        s.in_pass = false;
        s.current = nullptr;
    }
}

void create_postprocess() {
    auto &s = state();
    const VkDescriptorSetLayoutBinding bindings[]{
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo descriptor{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    descriptor.bindingCount = 2;
    descriptor.pBindings = bindings;
    check(vkCreateDescriptorSetLayout(s.device, &descriptor, nullptr, &s.post_layout),
          "vkCreateDescriptorSetLayout(postprocess)");

    const VkPushConstantRange options{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(std::uint32_t)};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &s.post_layout;
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &options;
    check(vkCreatePipelineLayout(s.device, &layout, nullptr, &s.post_pipeline_layout),
          "vkCreatePipelineLayout(postprocess)");

    VkShaderModuleCreateInfo shader{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    shader.codeSize = sizeof(psp_ge_post_spv);
    shader.pCode = psp_ge_post_spv;
    VkShaderModule module{};
    check(vkCreateShaderModule(s.device, &shader, nullptr, &module), "vkCreateShaderModule(postprocess)");
    VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipeline.layout = s.post_pipeline_layout;
    pipeline.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
        VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
    const auto result = vkCreateComputePipelines(s.device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &s.post_pipeline);
    vkDestroyShaderModule(s.device, module, nullptr);
    check(result, "vkCreateComputePipelines(postprocess)");

    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.magFilter = sampler.minFilter = VK_FILTER_LINEAR;
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    check(vkCreateSampler(s.device, &sampler, nullptr, &s.post_sampler), "vkCreateSampler(postprocess)");
    std::array layouts{s.post_layout, s.post_layout, s.post_layout};
    VkDescriptorSetAllocateInfo sets{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    sets.descriptorPool = s.descriptors;
    sets.descriptorSetCount = static_cast<std::uint32_t>(layouts.size());
    sets.pSetLayouts = layouts.data();
    check(vkAllocateDescriptorSets(s.device, &sets, s.post_sets.data()), "vkAllocateDescriptorSets(postprocess)");
    if (s.fxaa) s.post_aa = create_image(s.width, s.height, 1, false, false, true);
    if (s.fsr) {
        s.post_upscaled = create_image(s.output_width, s.output_height, 1, false, false, true);
        s.post_sharpened = create_image(s.output_width, s.output_height, 1, false, false, true);
    }
}

void transition(Image &i, VkImageLayout layout) {
    if (i.layout == layout)
        return;
    end_pass();
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = i.layout == VK_IMAGE_LAYOUT_UNDEFINED
                          ? 0
                          : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = i.layout;
    b.newLayout = layout;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = i.image;
    b.subresourceRange = {i.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0,
                          i.levels, 0, 1};
    vkCmdPipelineBarrier(state().command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    i.layout = layout;
}

void create_motion_pipeline() {
    auto &s = state();
    auto &d = s.dlss;
    std::array<VkDescriptorSetLayoutBinding, 6> bindings{};
    for (std::uint32_t i = 0; i < bindings.size(); ++i)
        bindings[i] = {i, i < 4 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                       1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo descriptor{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    descriptor.bindingCount = bindings.size();
    descriptor.pBindings = bindings.data();
    check(vkCreateDescriptorSetLayout(s.device, &descriptor, nullptr, &d.layout), "DLSS motion descriptors");
    VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 84};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &d.layout;
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &push;
    check(vkCreatePipelineLayout(s.device, &layout, nullptr, &d.pipeline_layout), "DLSS motion pipeline layout");
    VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    module.codeSize = sizeof(psp_ge_motion_spv);
    module.pCode = psp_ge_motion_spv;
    VkShaderModule shader{};
    check(vkCreateShaderModule(s.device, &module, nullptr, &shader), "DLSS motion shader");
    VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipeline.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    pipeline.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeline.stage.module = shader;
    pipeline.stage.pName = "main";
    pipeline.layout = d.pipeline_layout;
    const auto created = vkCreateComputePipelines(s.device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &d.pipeline);
    vkDestroyShaderModule(s.device, shader, nullptr);
    check(created, "DLSS motion pipeline");
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = s.descriptors;
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &d.layout;
    check(vkAllocateDescriptorSets(s.device, &allocate, &d.descriptor), "DLSS motion descriptor set");
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.magFilter = sampler.minFilter = VK_FILTER_NEAREST;
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    check(vkCreateSampler(s.device, &sampler, nullptr, &d.sampler), "DLSS motion sampler");
}

void blit_target_image(Image &source, Image &out) {
    transition(source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transition(out, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkImageAspectFlags aspect = source.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageBlit area{};
    area.srcSubresource = area.dstSubresource = {aspect, 0, 0, 1};
    area.srcOffsets[1] = {static_cast<std::int32_t>(source.width), static_cast<std::int32_t>(source.height), 1};
    area.dstOffsets[1] = {static_cast<std::int32_t>(out.width), static_cast<std::int32_t>(out.height), 1};
    vkCmdBlitImage(state().command, source.image, source.layout, out.image, out.layout, 1, &area,
                   source.depth ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
}

void copy_temporal_image(Image &source, Image &out) {
    transition(source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transition(out, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const VkImageAspectFlags aspect = source.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    const VkImageSubresourceLayers layer{aspect, 0, 0, 1};
    const VkImageCopy copy{layer, {}, layer, {}, {source.width, source.height, 1}};
    vkCmdCopyImage(state().command, source.image, source.layout, out.image, out.layout, 1, &copy);
}

void destroy_frame_generation(State &s) {
    auto &fg = s.generation;
    fg.previous.reset();
    fg.flow.reset();
    fg.midpoint.reset();
    destroy_buffer(fg.readback);
    if (fg.estimate) vkDestroyPipeline(s.device, fg.estimate, nullptr);
    if (fg.interpolate) vkDestroyPipeline(s.device, fg.interpolate, nullptr);
    if (fg.descriptors) vkFreeDescriptorSets(s.device, s.descriptors, 1, &fg.descriptors);
    if (fg.pipeline_layout) vkDestroyPipelineLayout(s.device, fg.pipeline_layout, nullptr);
    if (fg.layout) vkDestroyDescriptorSetLayout(s.device, fg.layout, nullptr);
    if (fg.sampler) vkDestroySampler(s.device, fg.sampler, nullptr);
    fg = {};
}

void create_frame_generation(State &s) {
    auto &fg = s.generation;
    std::array<VkDescriptorSetLayoutBinding, 4> bindings{};
    for (std::uint32_t i = 0; i < bindings.size(); ++i) {
        const auto type = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        bindings[i] = {i, type, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    }
    VkDescriptorSetLayoutCreateInfo descriptors{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    descriptors.bindingCount = bindings.size();
    descriptors.pBindings = bindings.data();
    check(vkCreateDescriptorSetLayout(s.device, &descriptors, nullptr, &fg.layout), "frame generation descriptors");

    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &fg.layout;
    check(vkCreatePipelineLayout(s.device, &layout, nullptr, &fg.pipeline_layout), "frame generation pipeline layout");
    const auto create_pipeline = [&](std::span<const std::uint32_t> code, VkPipeline &out) {
        VkShaderModuleCreateInfo shader{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        shader.codeSize = code.size_bytes();
        shader.pCode = code.data();
        VkShaderModule module{};
        check(vkCreateShaderModule(s.device, &shader, nullptr, &module), "frame generation shader");
        VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipeline.layout = fg.pipeline_layout;
        pipeline.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
            VK_SHADER_STAGE_COMPUTE_BIT, module, "main", nullptr};
        const auto result = vkCreateComputePipelines(s.device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &out);
        vkDestroyShaderModule(s.device, module, nullptr);
        check(result, "frame generation compute pipeline");
    };
    create_pipeline(psp_ge_fg_flow_spv, fg.estimate);
    create_pipeline(psp_ge_fg_interpolate_spv, fg.interpolate);

    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.magFilter = sampler.minFilter = VK_FILTER_LINEAR;
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    check(vkCreateSampler(s.device, &sampler, nullptr, &fg.sampler), "frame generation sampler");
    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    allocate.descriptorPool = s.descriptors;
    allocate.descriptorSetCount = 1;
    allocate.pSetLayouts = &fg.layout;
    check(vkAllocateDescriptorSets(s.device, &allocate, &fg.descriptors), "frame generation descriptor set");

    const auto w = s.output_width, h = s.output_height;
    fg.previous = create_image(w, h);
    fg.flow = create_image((w + 15) / 16, (h + 15) / 16, 1, false, false, true, VK_FORMAT_R16G16B16A16_SFLOAT);
    fg.midpoint = create_image(w, h, 1, false, false, true);
    create_buffer(fg.readback, VkDeviceSize(w) * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                  VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    fg.active = true;
}

void record_frame_readback(State &s, Image &image, const Buffer &readback) {
    transition(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {image.width, image.height, 1};
    vkCmdCopyImageToBuffer(s.command, image.image, image.layout, readback.buffer, 1, &copy);
    VkBufferMemoryBarrier barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = readback.buffer;
    barrier.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(s.command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 0, nullptr, 1, &barrier, 0, nullptr);
}

void generate_midpoint(State &s, Image &current, std::uint64_t vblank) {
    auto &fg = s.generation;
    if (!fg.active) return;
    if (current.width != fg.previous->width || current.height != fg.previous->height) {
        fg.has_previous = false;
        return;
    }
    if (fg.has_previous && vblank > fg.previous_vblank && vblank - fg.previous_vblank <= 4) {
        transition(*fg.previous, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        transition(current, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        transition(*fg.flow, VK_IMAGE_LAYOUT_GENERAL);
        transition(*fg.midpoint, VK_IMAGE_LAYOUT_GENERAL);
        const std::array<VkDescriptorImageInfo, 4> images{{
            {fg.sampler, fg.previous->view, fg.previous->layout},
            {fg.sampler, current.view, current.layout},
            {VK_NULL_HANDLE, fg.flow->view, fg.flow->layout},
            {VK_NULL_HANDLE, fg.midpoint->view, fg.midpoint->layout}}};
        std::array<VkWriteDescriptorSet, images.size()> writes{};
        for (std::uint32_t i = 0; i < writes.size(); ++i) {
            const auto type = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, fg.descriptors, i, 0, 1, type,
                         &images[i], nullptr, nullptr};
        }
        vkUpdateDescriptorSets(s.device, writes.size(), writes.data(), 0, nullptr);
        vkCmdBindDescriptorSets(s.command, VK_PIPELINE_BIND_POINT_COMPUTE, fg.pipeline_layout,
                                0, 1, &fg.descriptors, 0, nullptr);
        vkCmdBindPipeline(s.command, VK_PIPELINE_BIND_POINT_COMPUTE, fg.estimate);
        vkCmdDispatch(s.command, (fg.flow->width + 7) / 8, (fg.flow->height + 7) / 8, 1);
        const VkMemoryBarrier flow_ready{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT};
        vkCmdPipelineBarrier(s.command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 1, &flow_ready, 0, nullptr, 0, nullptr);
        vkCmdBindPipeline(s.command, VK_PIPELINE_BIND_POINT_COMPUTE, fg.interpolate);
        vkCmdDispatch(s.command, (current.width + 7) / 8, (current.height + 7) / 8, 1);
        record_frame_readback(s, *fg.midpoint, fg.readback);
        fg.pending = true;
    }
    copy_temporal_image(current, *fg.previous);
    fg.previous_vblank = vblank;
    fg.has_previous = true;
}

void complete_midpoint(State &s, std::uint64_t vblank) {
    auto &fg = s.generation;
    if (!fg.pending) {
        fg.rgba.clear();
        return;
    }
    fg.pending = false;
    fg.rgba.assign(fg.readback.mapped, fg.readback.mapped + fg.readback.size);
    const auto count = ++s.report.generated_frames;
    if (count == 1 || count % 120 == 0)
        std::cerr << "[frame-generation] produced=" << count << " vblank=" << vblank << '\n';
}

// A displayed buffer may be assembled by copying a different GE render target.
// Capture on the camera's target, at its last depth-tested projected draw.
const Batch *temporal_scene_end(const State &s, std::uint32_t target) {
    for (auto batch = s.batches.rbegin(); batch != s.batches.rend(); ++batch) {
        const auto &draw = batch->draw;
        if ((draw.framebuffer_address & address_mask) == target && batch->count &&
            !draw.through && !draw.clear_mode && draw.depth_test_enabled)
            return &*batch;
    }
    return nullptr;
}

void capture_temporal_scene(Target &target, const TemporalCamera &camera, std::uint64_t vblank) {
    auto &s = state();
    auto &capture = s.temporal;
    end_pass();
    const auto width = target.color->width;
    const auto height = target.color->height;
    if (!capture.color || capture.color->width != width || capture.color->height != height) {
        capture.color = create_image(width, height);
        capture.depth = create_image(width, height, 1, true);
    }
    if (!capture.probe.buffer)
        create_buffer(capture.probe, 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    auto copy_attachment = [&](Image &source, Image &snapshot, VkImageAspectFlags aspect,
                               VkDeviceSize offset) {
        transition(source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        transition(snapshot, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkImageSubresourceLayers layer{aspect, 0, 0, 1};
        const VkImageCopy image_copy{layer, {}, layer, {}, {width, height, 1}};
        vkCmdCopyImage(s.command, source.image, source.layout, snapshot.image, snapshot.layout,
                       1, &image_copy);
        transition(snapshot, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy probe_copy{};
        probe_copy.bufferOffset = offset;
        probe_copy.imageSubresource = layer;
        probe_copy.imageOffset = {static_cast<std::int32_t>(width / 2),
                                  static_cast<std::int32_t>(height / 2), 0};
        probe_copy.imageExtent = {1, 1, 1};
        vkCmdCopyImageToBuffer(s.command, snapshot.image, snapshot.layout, capture.probe.buffer,
                               1, &probe_copy);
    };
    copy_attachment(*target.color, *capture.color, VK_IMAGE_ASPECT_COLOR_BIT, 0);
    copy_attachment(*target.depth, *capture.depth, VK_IMAGE_ASPECT_DEPTH_BIT, 4);
    VkBufferMemoryBarrier barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = capture.probe.buffer;
    barrier.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(s.command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 0, nullptr, 1, &barrier, 0, nullptr);
    capture.previous_camera = capture.current_camera;
    capture.current_camera = camera;
    capture.pending_vblank = vblank;
    capture.pending = true;
}

void report_temporal_scene() {
    auto &s = state();
    auto &capture = s.temporal;
    if (!capture.pending) return;
    capture.pending = false;
    auto &report = s.report;
    std::memcpy(&report.temporal_scene_center_rgba, capture.probe.mapped, 4);
    std::memcpy(&report.temporal_scene_center_depth, capture.probe.mapped + 4, 4);
    ++report.temporal_scene_samples;
    const auto &camera = capture.current_camera;
    const auto &previous = capture.previous_camera;
    if (previous.weight && (camera.view != previous.view || camera.projection != previous.projection ||
                            camera.viewport != previous.viewport))
        ++report.temporal_camera_updates;
    if (report.temporal_scene_samples == 1 || report.temporal_scene_samples % 120 == 0)
        std::cerr << "[Vulkan temporal] sample=" << report.temporal_scene_samples
                  << " vblank=" << capture.pending_vblank
                  << " target=" << capture.current_camera.target
                  << " camera_weight=" << capture.current_camera.weight
                  << " camera_updates=" << report.temporal_camera_updates
                  << " center_rgba=" << report.temporal_scene_center_rgba
                  << " center_depth=" << report.temporal_scene_center_depth << '\n';
}

enum class PostPass : std::uint32_t { Fxaa, Easu, Rcas };

void postprocess(Image &input, Image &output, PostPass pass) {
    auto &s = state();
    transition(input, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    transition(output, VK_IMAGE_LAYOUT_GENERAL);
    const auto index = static_cast<std::uint32_t>(pass);
    const auto set = s.post_sets[index];
    const VkDescriptorImageInfo source{s.post_sampler, input.view, input.layout};
    const VkDescriptorImageInfo destination{VK_NULL_HANDLE, output.view, output.layout};
    const VkWriteDescriptorSet writes[]{
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &source},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1, 0, 1,
            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &destination}};
    vkUpdateDescriptorSets(s.device, 2, writes, 0, nullptr);
    vkCmdBindPipeline(s.command, VK_PIPELINE_BIND_POINT_COMPUTE, s.post_pipeline);
    vkCmdBindDescriptorSets(s.command, VK_PIPELINE_BIND_POINT_COMPUTE, s.post_pipeline_layout,
                            0, 1, &set, 0, nullptr);
    vkCmdPushConstants(s.command, s.post_pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(index), &index);
    vkCmdDispatch(s.command, (output.width + 7u) / 8u, (output.height + 7u) / 8u, 1);
}
VkDeviceSize allocate(VkDeviceSize bytes, VkDeviceSize alignment = 16) {
    auto &s = state();
    auto offset = (s.cursor + alignment - 1) / alignment * alignment;
    if (offset + bytes > s.arena.size)
        throw std::runtime_error("Vulkan upload arena exhausted");
    s.cursor = offset + bytes;
    return offset;
}
void update_model_descriptors() {
    auto &s=state();
    std::array<VkDescriptorBufferInfo,2> infos{{
        {s.raw_buffer.buffer,0,s.raw_buffer.size},{s.arena.buffer,0,sizeof(GeGpuModelState)}}};
    std::array<VkWriteDescriptorSet,2> writes{};
    for(unsigned i=0;i<2;++i) {
        writes[i].sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet=s.model_set;writes[i].dstBinding=i;writes[i].descriptorCount=1;
        writes[i].descriptorType=i==0 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        writes[i].pBufferInfo=&infos[i];
    }
    vkUpdateDescriptorSets(s.device,writes.size(),writes.data(),0,nullptr);
}
void reserve_raw_buffer() {
    auto &s=state();
    if(s.raw_vertices.size()>s.raw_buffer.size) {
        VkDeviceSize capacity=s.raw_buffer.size;
        while(capacity<s.raw_vertices.size()) capacity*=2;
        capacity=std::min(capacity,s.max_raw_bytes);
        if(capacity<s.raw_vertices.size()) throw std::runtime_error("GE raw vertex storage limit");
        destroy_buffer(s.raw_buffer);
        create_buffer(s.raw_buffer,capacity,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        update_model_descriptors();
    }
    if(!s.raw_vertices.empty()) std::memcpy(s.raw_buffer.mapped,s.raw_vertices.data(),s.raw_vertices.size());
}
void reserve_arena(VkDeviceSize bytes) {
    auto &s = state();
    if (bytes <= s.arena.size) return;
    // Called only after the previous fence and before recording. Keep dynamic
    // uniform offsets representable; never resize a buffer referenced by a GPU submission.
    if (bytes > std::numeric_limits<std::uint32_t>::max() / 2u)
        throw std::runtime_error("Vulkan frame exceeds the addressable upload buffer size");
    VkDeviceSize capacity = s.arena.size;
    while (capacity < bytes) capacity *= 2u;
    destroy_buffer(s.arena);
    create_buffer(s.arena, capacity, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    VkDescriptorBufferInfo bi{s.arena.buffer, 0, sizeof(Uniform)};
    VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wr.dstSet = s.uniform_set;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    wr.descriptorCount = 1;
    wr.pBufferInfo = &bi;
    vkUpdateDescriptorSets(s.device, 1, &wr, 0, nullptr);
    update_model_descriptors();
    s.report.upload_capacity_bytes = capacity;
}
#ifdef _WIN32
void initialize_local_video_memory(State &s, std::uint64_t luid_value, std::uint32_t node_mask) noexcept {
    s.memory_diagnostic = true;
    if (luid_value == 0u || !std::has_single_bit(node_mask)) return;
    LUID luid{};
    static_assert(sizeof(luid) == sizeof(luid_value));
    std::memcpy(&luid, &luid_value, sizeof(luid));
    Microsoft::WRL::ComPtr<IDXGIFactory4> factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&s.memory_adapter)))) {
        s.memory_node_index = static_cast<UINT>(std::countr_zero(node_mask));
    }
}

void report_local_video_memory(const State &s, std::uint64_t vblank) noexcept {
    DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
    const auto frame = static_cast<unsigned long long>(vblank);
    char dxgi_sample[96] = "local_bytes=unavailable";
    if (s.memory_adapter && SUCCEEDED(s.memory_adapter->QueryVideoMemoryInfo(
            s.memory_node_index, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory))) {
        std::snprintf(dxgi_sample, sizeof(dxgi_sample), "local_bytes=%llu budget_bytes=%llu",
                      static_cast<unsigned long long>(memory.CurrentUsage),
                      static_cast<unsigned long long>(memory.Budget));
    }
    VkDeviceSize pool_cursor_bytes = 0u;
    VkDeviceSize pool_live_bytes = 0u;
    for (const auto &page : std::span(s.texture_memory_pages).first(s.texture_memory_page_count)) {
        pool_cursor_bytes += page->cursor;
        pool_live_bytes += page->live_bytes;
    }
    std::fprintf(stderr, "[gpu-memory] vblank=%llu %s "
                         "vulkan_texture_allocated_bytes=%llu vulkan_texture_entries=%zu target_count=%zu "
                         "vulkan_texture_page_bytes=%llu vulkan_pooled_images=%llu vulkan_texture_page_resets=%llu "
                         "vulkan_texture_pool_cursor_bytes=%llu vulkan_texture_pool_live_bytes=%llu "
                         "vulkan_texture_pool_bound_bytes=%llu vulkan_texture_pool_range_reuses=%llu "
                         "vulkan_texture_pool_ineligible=%llu vulkan_texture_pool_full=%llu vulkan_texture_pool_failed=%llu\n",
                 frame, dxgi_sample,
                 static_cast<unsigned long long>(s.cached_image_bytes), s.textures.size(), s.targets.size(),
                 static_cast<unsigned long long>(s.texture_memory_page_count * kTextureMemoryPageBytes),
                 static_cast<unsigned long long>(s.pooled_texture_images),
                 static_cast<unsigned long long>(s.texture_memory_page_resets),
                 static_cast<unsigned long long>(pool_cursor_bytes),
                 static_cast<unsigned long long>(pool_live_bytes),
                 static_cast<unsigned long long>(s.texture_pool_bound_bytes),
                 static_cast<unsigned long long>(s.texture_memory_range_reuses),
                 static_cast<unsigned long long>(s.texture_pool_ineligible),
                 static_cast<unsigned long long>(s.texture_pool_full),
                 static_cast<unsigned long long>(s.texture_pool_failed));
}
#endif

void report_gpu_execution(State &s) noexcept {
    if (!s.execution_vblank) return;
    const auto vblank = *s.execution_vblank;
    s.execution_vblank.reset();
    std::array<std::uint64_t, 2> ticks{};
    if (vkGetQueryPoolResults(s.device, s.execution_queries, 0, ticks.size(), sizeof(ticks), ticks.data(),
                              sizeof(ticks.front()), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS) return;
    const auto elapsed = (ticks[1] - ticks[0]) & s.execution_timestamp_mask;
    if (elapsed != 0u)
        std::fprintf(stderr, "[gpu-execution] vblank=%llu duration_us=%.0f backend=vulkan\n",
                     static_cast<unsigned long long>(vblank), elapsed * s.execution_tick_ns / 1000.0);
}

void publish_frame_readback(State &s) {
    const auto &source = s.readback[s.write_readback_slot];
    if (s.readback[1].mapped) {
        // The fence has completed this slot. Keep it readable while the next
        // submission writes the other slot.
        s.published_readback_slot = s.write_readback_slot;
        s.write_readback_slot ^= 1u;
        s.report.game_frame_readback_bytes = source.size;
        return;
    }
    using Clock = std::chrono::steady_clock;
    const auto copy_started = s.timing_diagnostic ? Clock::now() : Clock::time_point{};
    s.rgba.assign(source.mapped, source.mapped + source.size);
    s.report.game_frame_readback_bytes = s.rgba.size();
    if (s.timing_diagnostic) {
        s.report.perf_readback_copy_ns +=
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - copy_started).count();
    }
}

void begin_commands() {
    auto &s = state();
    check(vkResetCommandPool(s.device, s.commands, 0), "vkResetCommandPool");
    s.cursor = 0;
    s.bound = {};
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(s.command, &bi), "vkBeginCommandBuffer");
    if (s.execution_queries) {
        vkCmdResetQueryPool(s.command, s.execution_queries, 0, 2);
        vkCmdWriteTimestamp(s.command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s.execution_queries, 0);
    }
    s.recording = true;
}
enum class Submission { Setup, UploadFlush, Frame };

void submit(Submission type, bool wait = true, std::optional<std::uint64_t> vblank = std::nullopt) {
    auto &s = state();
    end_pass();
    if (s.execution_queries && vblank)
        vkCmdWriteTimestamp(s.command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s.execution_queries, 1);
    check(vkEndCommandBuffer(s.command), "vkEndCommandBuffer");
    s.recording = false;
    check(vkResetFences(s.device, 1, &s.fence), "vkResetFences");
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s.command;
    using Clock = std::chrono::steady_clock;
    const auto enqueue_started = s.timing_diagnostic ? Clock::now() : Clock::time_point{};
    check(vkQueueSubmit(s.queue, 1, &si, s.fence), "vkQueueSubmit");
    if (s.timing_diagnostic) {
        ++s.report.perf_queue_submit_calls;
        s.report.perf_queue_submit_ns +=
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - enqueue_started).count();
    }
    if (s.execution_queries) s.execution_vblank = vblank;
    if (wait) {
        const auto wait_started = s.timing_diagnostic ? Clock::now() : Clock::time_point{};
        check(vkWaitForFences(s.device, 1, &s.fence, VK_TRUE, 10'000'000'000ull), "vkWaitForFences");
        if (s.timing_diagnostic) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - wait_started).count();
            if (type == Submission::Frame) {
                ++s.report.perf_wait_for_frame_calls;
                s.report.perf_wait_for_frame_ns += elapsed;
                s.report.perf_wait_for_frame_source_vblank = vblank.value_or(0);
            } else if (type == Submission::UploadFlush) {
                ++s.report.perf_upload_flush_wait_calls;
                s.report.perf_upload_flush_wait_ns += elapsed;
            }
        }
    } else {
        s.pending_submission = true;
    }
}
void upload(Image &image, std::span<const std::byte> pixels) {
    auto &s = state();
    if (image.levels == 0 || image.levels > kMaxTextureMipLevels)
        throw std::runtime_error("Invalid Vulkan texture mip count");
    std::array<VkBufferImageCopy, kMaxTextureMipLevels> copies;
    std::size_t offset = 0;
    // Texture-heavy HD frames may exceed the staging capacity cumulatively.
    // Submit completed uploads and reuse their memory only after the fence.
    if (pixels.size() > s.arena.size - ((s.cursor + 3u) & ~VkDeviceSize(3u))) {
        submit(Submission::UploadFlush);
        ++s.report.upload_batch_flushes;
        begin_commands();
    }
    auto base = allocate(pixels.size(), 4);
    std::memcpy(s.arena.mapped + base, pixels.data(), pixels.size());
    auto w = image.width, h = image.height;
    for (unsigned level = 0; level < image.levels; ++level) {
        const auto bytes = std::size_t(w) * h * 4;
        if (offset + bytes > pixels.size())
            throw std::runtime_error("Incomplete Vulkan texture mip chain");
        VkBufferImageCopy c{};
        c.bufferOffset = base + offset;
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
        c.imageExtent = {w, h, 1};
        copies[level] = c;
        offset += bytes;
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
    }
    transition(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(s.command, s.arena.buffer, image.image, image.layout, image.levels,
                           copies.data());
    transition(image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    s.report.transfer_bytes += pixels.size();
    s.report.uploaded_mip_levels += image.levels;
}
Target &target_for(std::uint32_t address) {
    auto &s = state();
    auto &p = s.targets[address & address_mask];
    if (!p) {
        p = std::make_unique<Target>();
        p->device = s.device;
        p->address = address & address_mask;
    }
    p->used_epoch = s.epoch;
    return *p;
}
void ensure_target(Target &t) {
    auto &s = state();
    // Small offscreen effects must not each allocate/rasterize a full Retina
    // screen. Preserve the configured pixel density at their logical GE size.
    const bool small = t.address != s.display && t.logical_width < 480 && t.logical_height < 272;
    const auto width = t.enhanced ? s.output_width :
        (small ? std::max(1u, (s.width * t.logical_width + 240u) / 480u) : s.width);
    const auto height = t.enhanced ? s.output_height :
        (small ? std::max(1u, (s.height * t.logical_height + 136u) / 272u) : s.height);
    if (t.color && t.color->width == width && t.color->height == height) return;
    if (t.framebuffer) vkDestroyFramebuffer(s.device, t.framebuffer, nullptr);
    t.framebuffer = VK_NULL_HANDLE;
    t.snapshot.reset();
    t.epoch = 0;
    t.color = create_image(width, height, 1, false, true, t.enhanced);
    t.depth = create_image(width, height, 1, true);
    std::array<VkImageView, 2> views{t.color->view, t.depth->view};
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = s.render_pass;
    fi.attachmentCount = 2;
    fi.pAttachments = views.data();
    fi.width = width;
    fi.height = height;
    fi.layers = 1;
    check(vkCreateFramebuffer(s.device, &fi, nullptr, &t.framebuffer), "vkCreateFramebuffer");
    transition(*t.color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearColorValue black{};
    VkImageSubresourceRange cr{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(s.command, t.color->image, t.color->layout, &black, 1, &cr);
}
void begin_target(Target &t) {
    auto &s = state();
    if (s.in_pass && s.current == &t)
        return;
    end_pass();
    ensure_target(t);
    if (t.epoch != s.epoch) {
        transition(*t.depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearDepthStencilValue zero{0, 0};
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        vkCmdClearDepthStencilImage(s.command, t.depth->image, t.depth->layout, &zero, 1, &range);
        t.epoch = s.epoch;
    }
    transition(*t.color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    transition(*t.depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    bi.renderPass = s.render_pass;
    bi.framebuffer = t.framebuffer;
    bi.renderArea.extent = {t.color->width, t.color->height};
    vkCmdBeginRenderPass(s.command, &bi, VK_SUBPASS_CONTENTS_INLINE);
    s.in_pass = true;
    s.current = &t;
    t.rendered = true;
}

Target &enhanced_target(std::unique_ptr<Target> &target, const Target &source) {
    if (!target) {
        target = std::make_unique<Target>();
        target->device = state().device;
        target->enhanced = true;
    }
    target->address = source.address;
    target->logical_width = source.logical_width;
    target->logical_height = source.logical_height;
    ensure_target(*target);
    return *target;
}

void render_motion(Target &target, const GeTemporalMatrix &previous_from_current,
                   const std::array<float, 2> &jitter, bool reset) {
    auto &s = state();
    auto &d = s.dlss;
    auto &h = d.history;
    std::array<Image *, 6> resources{target.depth.get(), reset ? target.depth.get() : h.depth.get(),
        target.color.get(), reset ? target.color.get() : h.color.get(), d.motion.get(), d.bias.get()};
    std::array<VkDescriptorImageInfo, 6> images{};
    std::array<VkWriteDescriptorSet, 6> writes{};
    for (std::uint32_t i = 0; i < images.size(); ++i) {
        const bool is_input = i < 4;
        auto &image = *resources[i];
        transition(image, is_input ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL);
        images[i] = {is_input ? d.sampler : VK_NULL_HANDLE, image.view, image.layout};
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, d.descriptor, i, 0, 1,
                     is_input ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                     &images[i]};
    }
    vkUpdateDescriptorSets(s.device, writes.size(), writes.data(), 0, nullptr);
    struct Push {
        GeTemporalMatrix previous_from_current;
        std::array<float, 2> current_jitter, previous_jitter;
        std::uint32_t reset;
    } push{previous_from_current, jitter, h.jitter, reset ? 1u : 0u};
    static_assert(sizeof(Push) == 84);
    vkCmdBindPipeline(s.command, VK_PIPELINE_BIND_POINT_COMPUTE, d.pipeline);
    vkCmdBindDescriptorSets(s.command, VK_PIPELINE_BIND_POINT_COMPUTE, d.pipeline_layout, 0, 1,
                            &d.descriptor, 0, nullptr);
    vkCmdPushConstants(s.command, d.pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(s.command, (target.color->width + 7u) / 8u, (target.color->height + 7u) / 8u, 1);
    transition(*d.motion, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    transition(*d.bias, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

bool reconstruct_temporal_scene(Target &target, const GeTemporalMatrix &world_to_clip,
                                const GeTemporalMatrix &clip_to_world,
                                const std::array<float, 2> &jitter, const TemporalCamera &camera,
                                std::uint64_t vblank) {
    auto &s = state();
    auto &d = s.dlss;
    if (target.color->width != s.width || target.color->height != s.height) return false;
    end_pass();
    auto &history = d.history;
    if (!d.motion) {
        d.motion = create_image(s.width, s.height, 1, false, false, true, VK_FORMAT_R16G16_SFLOAT);
        d.bias = create_image(s.width, s.height, 1, false, false, true, VK_FORMAT_R8_UNORM);
        history.color = create_image(s.width, s.height);
        history.depth = create_image(s.width, s.height, 1, true);
    }
    auto &output = enhanced_target(d.scene, target);
    const auto previous_from_current = ge_temporal_multiply(history.world_to_clip, clip_to_world);
    const bool reset = !history.vblank || vblank > history.vblank + 4 || history.target != target.address;
    render_motion(target, previous_from_current, jitter, reset);
    transition(*output.color, VK_IMAGE_LAYOUT_GENERAL);
    const auto resource = [](const Image &image) {
        return VulkanDlssImage{image.image, image.view, image.format, image.width, image.height};
    };
    bool reconstructed{};
    if (d.fsr) {
        const auto &p = camera.projection;
        const float near_depth = std::abs(p[14] / (-p[11] - p[10]));
        const float far_depth = std::abs(p[14] / (p[11] - p[10]));
        const float near_plane = std::clamp(std::min(near_depth, far_depth), .01f, 10.0f);
        const float far_plane = std::clamp(std::max(near_depth, far_depth), near_plane + 1.0f, 10000.0f);
        const float fov = 2.0f * std::atan(1.0f / std::abs(p[5]));
        const float milliseconds = reset ? 16.67f : static_cast<float>(vblank - history.vblank) * 16.67f;
        reconstructed = d.fsr->evaluate(s.command, resource(*target.color), resource(*target.depth),
            resource(*d.motion), resource(*d.bias), resource(*output.color), jitter[0], jitter[1],
            milliseconds, near_plane, far_plane, fov, reset);
    } else {
        reconstructed = d.sdk->evaluate(s.command, resource(*target.color), resource(*target.depth),
            resource(*d.motion), resource(*d.bias), resource(*output.color), jitter[0], jitter[1], reset, d.preset);
    }
    if (!reconstructed) {
        d.active = s.report.dlss_active = s.report.fsr_temporal_active = false;
        s.report.message += "; temporal upscaling fell back to spatial scaling";
        history.vblank = 0;
        std::cerr << "[temporal upscaling] evaluation failed; using spatial scaling for this session\n";
        return false;
    }
    copy_temporal_image(*target.color, *history.color);
    copy_temporal_image(*target.depth, *history.depth);
    history.world_to_clip = world_to_clip;
    history.jitter = jitter;
    history.vblank = vblank;
    history.target = target.address;
    blit_target_image(*target.depth, *output.depth);
    output.epoch = s.epoch;
    output.rendered = true;
    s.report.dlss_active = !d.fsr;
    s.report.fsr_temporal_active = bool(d.fsr);
    if (++d.frames == 1 || d.frames % 120 == 0)
        std::cerr << (d.fsr ? "[FSR] " : "[DLSS] ") << "evaluate frames=" << d.frames << " vblank=" << vblank << " render="
                  << s.width << 'x' << s.height << " present=" << s.output_width << 'x' << s.output_height << '\n';
    return true;
}
bool is_feedback(const GeGpuDrawDescriptor &d) {
    // Only VRAM can alias a framebuffer. Main RAM can have identical low
    // address bits, but its textures must still be decoded and uploaded.
    const auto physical = d.texture_address & 0x3fffffffu;
    return d.texture_enabled && (physical & 0x3f000000u) == 0x04000000u &&
           state().targets.contains(physical & address_mask);
}
VkSampler sampler_for(const GeGpuDrawDescriptor &d, bool feedback, std::uint32_t image_levels) {
    auto &s = state();
    std::uint64_t key = 0;
    key |= d.texture_min_linear;
    key |= std::uint64_t(d.texture_mag_linear) << 1;
    key |= std::uint64_t(d.texture_clamp_u) << 2;
    key |= std::uint64_t(d.texture_clamp_v) << 3;
    key |= std::uint64_t(d.texture_mipmap_linear) << 4;
    key |= std::uint64_t(d.texture_mipmap_enabled) << 5;
    key |= std::uint64_t(feedback) << 6;
    key |= std::uint64_t(feedback ? 0 : image_levels-1) << 8;
    key |= std::uint64_t(feedback ? 0 : d.texture_level_mode) << 16;
    key |= std::uint64_t(feedback ? 0 : d.texture_selected_level) << 24;
    auto found = s.samplers.find(key);
    if (found != s.samplers.end())
        return found->second;
    VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    ci.anisotropyEnable = !feedback && d.texture_mipmap_enabled && image_levels > 1 &&
        d.texture_level_mode != 1 && s.anisotropy > 1.0f;
    ci.magFilter = (ci.anisotropyEnable || d.texture_mag_linear) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.minFilter = (ci.anisotropyEnable || d.texture_min_linear) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    ci.mipmapMode =
        (ci.anisotropyEnable || d.texture_mipmap_linear) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.addressModeU =
        d.texture_clamp_u ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
    ci.addressModeV =
        d.texture_clamp_v ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
    ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    ci.maxLod = !feedback && d.texture_mipmap_enabled ? float(image_levels-1) : 0;
    ci.maxAnisotropy = ci.anisotropyEnable ? s.anisotropy : 1.0f;
    // MoltenVK's portability subset does not support sampler LOD bias. Apply
    // it in the fragment shader, which also works on ordinary Vulkan drivers.
    ci.mipLodBias = 0;
    if (!feedback && d.texture_level_mode == 1) {
        ci.minLod = ci.maxLod = std::clamp(float(d.texture_selected_level), 0.0f, ci.maxLod);
        ci.mipLodBias = 0;
    }
    VkSampler sampler{};
    check(vkCreateSampler(s.device, &ci, nullptr, &sampler), "vkCreateSampler");
    s.samplers.emplace(key, sampler);
    return sampler;
}
VkDescriptorSet descriptor(Image &i, VkSampler sampler) {
    auto key = std::uint64_t(reinterpret_cast<std::uintptr_t>(sampler));
    auto it = i.descriptors.find(key);
    if (it != i.descriptors.end())
        return it->second;
    auto &s = state();
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = s.descriptors;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &s.texture_layout;
    VkDescriptorSet set{};
    auto allocation = vkAllocateDescriptorSets(s.device, &ai, &set);
    if ((allocation == VK_ERROR_OUT_OF_POOL_MEMORY || allocation == VK_ERROR_FRAGMENTED_POOL) &&
        s.report.vulkan_retired_texture_count != 0u) {
        drain_retired_textures(s, s.report.vulkan_retired_texture_count);
        allocation = vkAllocateDescriptorSets(s.device, &ai, &set);
    }
    check(allocation, "vkAllocateDescriptorSets(texture)");
    VkDescriptorImageInfo ii{sampler, i.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wr.dstSet = set;
    wr.dstBinding = 0;
    wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &ii;
    vkUpdateDescriptorSets(s.device, 1, &wr, 0, nullptr);
    i.descriptors.emplace(key, set);
    ++s.report.texture_descriptor_sets_allocated;
    return set;
}
unsigned blend_variant(const GeGpuDrawDescriptor &d) {
    if (!d.blend_enabled || d.clear_mode)
        return 0;
    auto eq = d.blend_equation & 7u, src = d.blend_source_factor & 15u,
         dst = d.blend_dest_factor & 15u;
    if (eq == 0 && src == 2 && dst == 3)
        return 1;
    if (eq == 0 && src == 10 && dst == 10) {
        auto a = d.blend_fix_source & 0xffffffu, b = d.blend_fix_dest & 0xffffffu;
        if (a == 0xffffffu && b == 0)
            return 0;
        if (a == 0xffffffu && b == 0xffffffu)
            return 2;
        if (((a & 255) + (b & 255) == 255) && (((a >> 8) & 255) + ((b >> 8) & 255) == 255) &&
            (((a >> 16) & 255) + ((b >> 16) & 255) == 255))
            return 3;
    }
    if (eq == 0 && src == 2 && dst == 10 && (d.blend_fix_dest & 0xffffffu) == 0xffffffu)
        return 4;
    return 5;
}
VkCompareOp compare(std::uint32_t fn) {
    constexpr VkCompareOp ops[] = {VK_COMPARE_OP_NEVER,   VK_COMPARE_OP_ALWAYS,
                                   VK_COMPARE_OP_EQUAL,   VK_COMPARE_OP_NOT_EQUAL,
                                   VK_COMPARE_OP_LESS,    VK_COMPARE_OP_LESS_OR_EQUAL,
                                   VK_COMPARE_OP_GREATER, VK_COMPARE_OP_GREATER_OR_EQUAL};
    return ops[fn & 7u];
}
VkColorComponentFlags color_mask(const GeGpuDrawDescriptor &d) {
    if (d.clear_mode)
        return (d.clear_color ? 7u : 0u) | (d.clear_alpha ? 8u : 0u);
    VkColorComponentFlags mask{};
    for (unsigned i = 0; i < 4; ++i)
        if (((d.color_write_mask >> (8 * i)) & 255) != 255)
            mask |= 1u << i;
    return mask;
}
VkPipeline pipeline_for(const Batch &batch) {
    auto &s = state();
    auto &d = batch.draw;
    bool clear = d.clear_mode;
    bool depth = clear ? d.clear_depth : (d.depth_test_enabled || d.depth_write_enabled);
    bool write = clear ? d.clear_depth : d.depth_write_enabled;
    auto fn = clear || !d.depth_test_enabled ? 1u : d.depth_function;
    bool cull = batch.hardware && batch.transform.cull_enabled && !clear;
    unsigned blend = blend_variant(d);
    std::uint64_t key = color_mask(d) | (std::uint64_t(depth) << 4) | (std::uint64_t(write) << 5) |
                        (std::uint64_t(fn & 7u) << 6) | (std::uint64_t(blend) << 9) |
                        (std::uint64_t(cull) << 12) |
                        (std::uint64_t(batch.transform.accept_counter_clockwise) << 13) |
                        (std::uint64_t(batch.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP) << 14) |
                        (std::uint64_t(batch.packed) << 15) | (std::uint64_t(batch.raw) << 16);
    auto it = s.pipelines.find(key);
    if (it != s.pipelines.end())
        return it->second;
    std::array<VkPipelineShaderStageCreateInfo, 2> shaders{};
    for (auto &sh : shaders) {
        sh.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        sh.pName = "main";
    }
    shaders[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    shaders[0].module = batch.raw ? s.model_vertex_shader : (batch.packed ? s.packed_vertex_shader : s.vertex_shader);
    shaders[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    shaders[1].module = s.fragment_shader;
    VkVertexInputBindingDescription binding{0, sizeof(GeGpuVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    std::array<VkVertexInputAttributeDescription, 5> attrs{
        {{0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(GeGpuVertex, x)},
         {1, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(GeGpuVertex, rgba)},
         {2, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(GeGpuVertex, u)},
         {3, 0, VK_FORMAT_R32_SFLOAT, offsetof(GeGpuVertex, q)},
         {4, 0, VK_FORMAT_R32_SFLOAT, offsetof(GeGpuVertex, fog_factor)}}};
    // The GE's 0x0115 layout is ten bytes. Integer vertex fetch plus the
    // packed shader replaces the per-vertex CPU decode, without changing
    // normalization, 5551 colour expansion or affine lighting rounding.
    constexpr std::array<VkVertexInputAttributeDescription, 4> packed_attrs{{
        {0, 0, VK_FORMAT_R8G8_UINT, 0}, {1, 0, VK_FORMAT_R16_UINT, 2},
        {2, 0, VK_FORMAT_R16G16_SINT, 4}, {3, 0, VK_FORMAT_R16_SINT, 8}}};
    VkPipelineVertexInputStateCreateInfo vi{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &binding;
    vi.vertexAttributeDescriptionCount = attrs.size();
    vi.pVertexAttributeDescriptions = attrs.data();
    if (batch.packed) {
        binding.stride = 10;
        vi.vertexAttributeDescriptionCount = packed_attrs.size();
        vi.pVertexAttributeDescriptions = packed_attrs.data();
    }
    if (batch.raw) { vi.vertexBindingDescriptionCount=0; vi.vertexAttributeDescriptionCount=0; }
    VkPipelineInputAssemblyStateCreateInfo ia{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = batch.topology;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = cull ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    rs.frontFace = batch.transform.accept_counter_clockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                                                            : VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{
        VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable = depth;
    ds.depthWriteEnable = write;
    ds.depthCompareOp = compare(fn);
    VkPipelineColorBlendAttachmentState blend_state{};
    blend_state.colorWriteMask = color_mask(d);
    blend_state.blendEnable = blend != 0 && blend != 5;
    blend_state.colorBlendOp = blend_state.alphaBlendOp = VK_BLEND_OP_ADD;
    blend_state.srcColorBlendFactor = blend == 1 || blend == 4 ? VK_BLEND_FACTOR_SRC_ALPHA
                                      : blend == 3             ? VK_BLEND_FACTOR_CONSTANT_COLOR
                                                               : VK_BLEND_FACTOR_ONE;
    blend_state.dstColorBlendFactor = blend == 1   ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA
                                      : blend == 3 ? VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR
                                      : blend == 2 || blend == 4 ? VK_BLEND_FACTOR_ONE
                                                                 : VK_BLEND_FACTOR_ZERO;
    blend_state.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    blend_state.dstAlphaBlendFactor = blend == 1 ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA
                                      : blend == 2 || blend == 4 ? VK_BLEND_FACTOR_ONE
                                                                 : VK_BLEND_FACTOR_ZERO;
    VkPipelineColorBlendStateCreateInfo cb{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &blend_state;
    std::array<VkDynamicState, 3> dyn{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                                      VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = dyn.size();
    dy.pDynamicStates = dyn.data();
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    ci.stageCount = 2;
    ci.pStages = shaders.data();
    ci.pVertexInputState = &vi;
    ci.pInputAssemblyState = &ia;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms;
    ci.pDepthStencilState = &ds;
    ci.pColorBlendState = &cb;
    ci.pDynamicState = &dy;
    ci.layout = s.pipeline_layout;
    ci.renderPass = s.render_pass;
    VkPipeline p{};
    check(vkCreateGraphicsPipelines(s.device, VK_NULL_HANDLE, 1, &ci, nullptr, &p),
          "vkCreateGraphicsPipelines");
    s.pipelines.emplace(key, p);
    s.report.unique_pipeline_keys = s.pipelines.size();
    return p;
}

Uniform uniforms(const Batch &b, const Target &t, bool textured) {
    Uniform u;
    const auto &d = b.draw;
    if (b.hardware) {
        const auto &h = b.transform;
        auto row = [&](int r) {
            return std::array<float, 4>{h.model_to_clip[r], h.model_to_clip[r + 4],
                                        h.model_to_clip[r + 8], h.model_to_clip[r + 12]};
        };
        auto combine = [](auto a, float sa, auto c, float sc) {
            for (int i = 0; i < 4; ++i)
                a[i] = a[i] * sa + c[i] * sc;
            return a;
        };
        auto w = row(3);
        float sx = 2.0f / t.logical_width, sy = 2.0f / t.logical_height;
        u.row0 = combine(row(0), h.viewport_scale_x * sx, w,
                         (h.viewport_center_x - h.viewport_offset_x) * sx - 1);
        // Vulkan framebuffer Y increases downward, as PSP screen coordinates do.
        u.row1 = combine(row(1), h.viewport_scale_y * sy, w,
                         (h.viewport_center_y - h.viewport_offset_y) * sy - 1);
        u.row2 = combine(row(2), h.viewport_scale_z / 65535.0f, w, h.viewport_center_z / 65535.0f);
        u.row3 = w;
        u.view_z = h.model_to_view_z;
        u.uv = {h.uv_scale_u, h.uv_scale_v, h.uv_offset_u, h.uv_offset_v};
        u.fog = {h.fog_end, h.fog_slope, 0, 0};
        u.mode = {1u, h.depth_clip_enabled ? 1u : 0u, h.vertex_color_affine ? 1u : 0u, 0u};
        u.color_mul = h.vertex_color_mul;
        u.color_add = h.vertex_color_add;
    } else
        u.uv = {2.0f / t.logical_width, 2.0f / t.logical_height, 0, 0};
    if (!d.clear_mode) {
        u.pixel[0] = (d.alpha_test_enabled ? 1u : 0u) | ((d.alpha_function & 7u) << 8) |
                     ((d.alpha_reference & 255u) << 16) | ((d.alpha_mask & 255u) << 24);
        u.pixel[1] = (d.texture_function & 7u) | (std::uint32_t(d.texture_use_alpha) << 8) |
                     (std::uint32_t(d.texture_double_color) << 16) |
                     (std::uint32_t(textured) << 24);
        u.pixel[2] = d.texture_env;
        u.pixel[3] = (d.fog_color & 0xffffffu) | (std::uint32_t(d.fog_enabled) << 24);
    }
    u.format[0] = d.framebuffer_format;
    if (textured && !is_feedback(d) && d.texture_level_mode != 1)
        u.fog[2] = std::clamp(d.texture_level_offset16 / 16.0f, -2.0f, 2.0f);
    return u;
}
void fail(const char *where, const std::exception &e) {
    auto &s = state();
    s.report.message = std::string(where) + ": " + e.what();
    s.report.message += "; texture_bytes=" + std::to_string(s.report.resident_texture_bytes) +
        " target_bytes=" + std::to_string(s.report.resident_target_bytes) +
        " targets=" + std::to_string(s.targets.size()) +
        " pipelines=" + std::to_string(s.pipelines.size()) +
        " upload_bytes=" + std::to_string(s.cursor) +
        " batches=" + std::to_string(s.batches.size());
    std::cerr << "[Vulkan] " << s.report.message << '\n';
}

// Account for shared images when references actually change. Reconstructing
// this set twice per frame walked thousands of cold historical cache entries.
void set_texture_image(Texture &texture, std::shared_ptr<Image> image) {
    auto &s = state();
    if (texture.image == image) return;
    if (texture.image && --texture.image->cache_references == 0)
        s.cached_image_bytes -= texture.image->allocated_bytes;
    texture.image = std::move(image);
    if (texture.image && texture.image->cache_references++ == 0)
        s.cached_image_bytes += texture.image->allocated_bytes;
}

void clear_pending_texture(Texture &texture) {
    state().pending_texture_bytes -= texture.pending.size();
    texture.pending.clear();
}

void retain_frame_image(const std::shared_ptr<Image> &image) {
    auto &s = state();
    if (!s.async_readback || image->retained_epoch == s.epoch) return;
    s.inflight_images.push_back(image);
    image->retained_epoch = s.epoch;
    ++s.report.inflight_image_references;
}

void prune_caches(std::vector<std::shared_ptr<Image>> &recyclable, bool recycle_for_pending_upload) {
    auto &s = state();
    VkDeviceSize recyclable_bytes = 0u;
    // GPU work has completed here. Mark this frame's actual references before
    // eviction; merely counting entries allowed a few large HD images to use
    // gigabytes even though TextureCacheMB was set to 256.
    const auto over_bytes = [&] { return s.cached_image_bytes + s.pending_texture_bytes > s.texture_cache_bytes; };
    const auto over_budget = [&] { return over_bytes() || s.textures.size() > s.texture_cache_entries; };
    if (over_budget()) {
        for (const auto &b : s.batches) {
            if (!b.draw.texture_enabled || is_feedback(b.draw)) continue;
            if (auto *texture=find_texture(texture_key(b.draw))) texture->used_epoch=s.epoch;
        }
        std::vector<std::pair<std::uint64_t, std::uint64_t>> unused;
        for (const auto &[key, t] : s.textures) {
            ++s.report.texture_eviction_entries_scanned;
            if (t.used_epoch != s.epoch) unused.emplace_back(t.used_epoch, key);
        }
        const bool prefer_aliases = s.prefer_shared_texture_eviction && !over_bytes();
        if (prefer_aliases) std::sort(unused.begin(), unused.end());
        const auto evict = [&](auto it) {
            const auto key = it->first;
            auto &t = it->second;
            if (s.timing_diagnostic && t.image) {
                if (t.image->cache_references > 1)
                    ++s.report.vulkan_evicted_texture_aliases;
                else
                    ++s.report.vulkan_evicted_last_image_refs;
            }
            const bool exclusively_cached = (s.recycle_texture_object_limit != 0u || s.defer_texture_release) &&
                t.image && t.image->cache_references == 1 && t.image.use_count() == 1;
            constexpr VkDeviceSize recycle_budget = 16u * 1024u * 1024u;
            if (recycle_for_pending_upload && exclusively_cached && !t.image->retired &&
                t.image->format == kColor &&
                !t.image->depth && recyclable.size() < s.recycle_texture_object_limit &&
                t.image->allocated_bytes <= recycle_budget - recyclable_bytes) {
                recyclable.push_back(t.image);
                t.image->retired = true;
                recyclable_bytes += t.image->allocated_bytes;
            } else if (s.defer_texture_release && exclusively_cached &&
                s.report.vulkan_retired_texture_count < s.retired_textures.size() &&
                s.report.vulkan_retired_texture_bytes + t.image->allocated_bytes <= 32u * 1024u * 1024u &&
                s.report.vulkan_retired_texture_descriptors + t.image->descriptors.size() <= 256u &&
                s.cached_image_bytes + s.pending_texture_bytes + s.report.vulkan_retired_texture_bytes <=
                    s.texture_cache_bytes) {
                const auto tail = (s.retired_texture_head + s.report.vulkan_retired_texture_count) %
                    s.retired_textures.size();
                s.retired_textures[tail] = t.image;
                t.image->retired = true;
                s.report.vulkan_retired_texture_bytes += t.image->allocated_bytes;
                s.report.vulkan_retired_texture_descriptors += t.image->descriptors.size();
                ++s.report.vulkan_retired_texture_count;
            }
            clear_pending_texture(t);
            set_texture_image(t, {});
            auto &cached=s.texture_lookups[texture_lookup_bucket(key)];
            if(cached.key==key) cached={};
            s.textures.erase(it);
            ++s.report.evicted_textures;
        };
        if (prefer_aliases) {
            // When only the lookup-entry limit is exceeded, retain the last
            // cached reference to an image whenever another sampler alias can
            // go. A returning alias can adopt the retained image.
            for (const auto &[age, key] : unused) {
                if (!over_budget()) break;
                const auto it = s.textures.find(key);
                const auto &texture = it->second;
                if (texture.image && texture.image->cache_references > 1 &&
                    texture.pending.empty() && texture.pending_replacement == 0)
                    evict(it);
            }
            for (const auto &[age, key] : unused) {
                if (!over_budget()) break;
                if (const auto it = s.textures.find(key); it != s.textures.end()) evict(it);
            }
        } else {
            // Keep the same (age, key) order while visiting only the entries
            // needed to bring the cache back within budget.
            const auto oldest_first = std::greater<>{};
            std::make_heap(unused.begin(), unused.end(), oldest_first);
            while (!unused.empty() && over_budget()) {
                std::pop_heap(unused.begin(), unused.end(), oldest_first);
                const auto key = unused.back().second;
                unused.pop_back();
                evict(s.textures.find(key));
            }
        }
    }
    // Weak aliases own no GPU memory. Clean them periodically, not every frame.
    if (s.epoch % 120 == 0) {
        std::erase_if(s.shared_images, [](const auto &item) { return item.second.expired(); });
        std::erase_if(s.shared_replacements, [](const auto &item) { return item.second.expired(); });
    }
    // PSP reuses VRAM addresses for scratch targets. Native-size attachments
    // at every historical address must not accumulate for the whole session.
    std::erase_if(s.targets, [&](const auto &item) {
        return item.first != s.display && item.second->used_epoch + 8u < s.epoch;
    });
}

std::shared_ptr<Image> reuse_texture_object(std::vector<std::shared_ptr<Image>> &recyclable,
                                            const Texture &texture) {
    const auto found = std::find_if(recyclable.begin(), recyclable.end(), [&](const auto &image) {
        return image.use_count() == 1 && image->cache_references == 0 &&
            image->width == texture.width && image->height == texture.height && image->levels == texture.levels;
    });
    if (found == recyclable.end()) return {};

    // The old weak cache entries must expire before the next lookup. Move the
    // Vulkan ownership into a new wrapper, leaving the old wrapper empty.
    auto image = std::make_shared<Image>();
    Image &old = **found;
    image->device = old.device;
    image->pool = old.pool;
    image->image = std::exchange(old.image, VK_NULL_HANDLE);
    image->view = std::exchange(old.view, VK_NULL_HANDLE);
    image->memory = std::exchange(old.memory, VK_NULL_HANDLE);
    image->memory_page = std::move(old.memory_page);
    image->memory_page_offset = old.memory_page_offset;
    image->descriptors.swap(old.descriptors);
    image->layout = old.layout;
    image->format = old.format;
    image->width = old.width;
    image->height = old.height;
    image->levels = old.levels;
    image->allocated_bytes = old.allocated_bytes;
    found->reset();
    if (found != recyclable.end() - 1) *found = std::move(recyclable.back());
    recyclable.pop_back();
    return image;
}

void report_cache_memory() {
    auto &s = state();
    s.report.resident_texture_bytes = s.cached_image_bytes;
    s.report.resident_target_count = s.targets.size();
    s.report.resident_target_bytes = 0;
    for (const auto &[key, target] : s.targets)
        for (const auto &image : {target->color, target->depth, target->snapshot})
            if (image) s.report.resident_target_bytes += image->allocated_bytes;
}
bool extension(const std::vector<VkExtensionProperties> &list, const char *name) {
    return std::any_of(list.begin(), list.end(),
                       [&](auto &p) { return std::strcmp(p.extensionName, name) == 0; });
}
void create_backend() {
    auto &s = state();
    std::uint32_t count{};
    check(vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr),
          "vkEnumerateInstanceExtensionProperties");
    std::vector<VkExtensionProperties> extensions(count);
    check(vkEnumerateInstanceExtensionProperties(nullptr, &count, extensions.data()),
          "vkEnumerateInstanceExtensionProperties");
    std::vector<const char *> enabled;
    bool portability = extension(extensions, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
    if (portability)
        enabled.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
    s.dlss.sdk = std::make_unique<VulkanDlss>();
    std::vector<std::string> ngx_instance, ngx_device;
    const auto append_required = [&](const std::vector<std::string> &names) {
        if (!std::all_of(names.begin(), names.end(), [&](const auto &name) {
                return extension(extensions, name.c_str());
            })) return false;
        for (const auto &name : names)
            if (std::none_of(enabled.begin(), enabled.end(), [&](const char *n) { return name == n; }))
                enabled.push_back(name.c_str());
        return true;
    };
    const bool ngx_instance_ready = s.dlss.sdk->extensions(VK_NULL_HANDLE, VK_NULL_HANDLE, ngx_instance) &&
                                    append_required(ngx_instance);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "PSPRecomp GE";
    app.apiVersion = VK_API_VERSION_1_1;
#if VCS_HAS_FSR_SDK
    std::uint32_t loader_version{};
    if (vkEnumerateInstanceVersion(&loader_version) == VK_SUCCESS && loader_version >= VK_API_VERSION_1_2)
        app.apiVersion = VK_API_VERSION_1_2;
#endif
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.pApplicationInfo = &app;
    ci.enabledExtensionCount = enabled.size();
    ci.ppEnabledExtensionNames = enabled.data();
    if (portability)
        ci.flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    const char *validation = "VK_LAYER_KHRONOS_validation";
    if (const char *value = std::getenv("PSPRECOMP_VULKAN_VALIDATION");
        value && *value && std::strcmp(value, "0") != 0) {
        std::uint32_t layers{};
        check(vkEnumerateInstanceLayerProperties(&layers, nullptr),
              "vkEnumerateInstanceLayerProperties");
        std::vector<VkLayerProperties> list(layers);
        check(vkEnumerateInstanceLayerProperties(&layers, list.data()),
              "vkEnumerateInstanceLayerProperties");
        if (std::any_of(list.begin(), list.end(),
                        [&](auto &x) { return std::strcmp(x.layerName, validation) == 0; })) {
            ci.enabledLayerCount = 1;
            ci.ppEnabledLayerNames = &validation;
            s.validation = true;
        } else
            throw std::runtime_error(
                "Vulkan validation requested, but VK_LAYER_KHRONOS_validation is missing");
    }
    check(vkCreateInstance(&ci, nullptr, &s.instance), "vkCreateInstance");
    s.report.instance_created = true;
    const auto adapters = vulkan_adapters(s.instance, std::getenv("PSPRECOMP_VULKAN_ALLOW_CPU_DEVICE") != nullptr,
                                          s.fxaa || s.fsr || s.dlss.requested || s.dlss.fsr_requested);
    s.report.physical_device_count = static_cast<uint32_t>(adapters.size());
    const char *requested = std::getenv("PSPRECOMP_VULKAN_DEVICE");
    const std::string selector = requested ? requested : "";
    const bool index_selector = !selector.empty() && selector.find_first_not_of("0123456789") == std::string::npos;
    const VulkanAdapter *selected_adapter = nullptr;
    int best = -1;
    for (const auto &adapter : adapters) {
        const auto &p = adapter.properties;
        if (!selector.empty()) {
            const bool match = selector.starts_with("uuid:") ? selector == adapter.id :
                index_selector ? selector == std::to_string(adapter.index) :
                std::string_view(p.deviceName).find(selector) != std::string_view::npos;
            if (!match) continue;
        }
        const int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 :
                          p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
        if (score <= best) continue;
        best = score;
        selected_adapter = &adapter;
    }
    if (!selected_adapter) {
        if (!selector.empty())
            throw std::runtime_error("Requested Vulkan adapter is unavailable: " + selector);
        throw std::runtime_error("No Vulkan hardware graphics device found");
    }
    s.physical = selected_adapter->device;
    s.queue_family = selected_adapter->graphics_queue;
    const auto &selected = selected_adapter->properties;
    if (selected.apiVersion >= VK_API_VERSION_1_1) {
        const char *pool = std::getenv("PSPRECOMP_VULKAN_TEXTURE_MEMORY_POOL");
        if (!pool && s.performance_tuning) pool = "small";
        if (pool) {
            if (std::strcmp(pool, "1") == 0) {
                s.texture_memory_pool_max_image_bytes = kTextureMemoryPageBytes / 4u;
            } else if (std::strcmp(pool, "small") == 0 || std::strcmp(pool, "small-reclaim") == 0) {
                // Save the same bounded page budget for batches of small textures.
                s.texture_memory_pool_max_image_bytes = 128u * 1024u;
                s.reuse_texture_page_ranges = std::strcmp(pool, "small-reclaim") == 0;
            }
        }
    }
    if (const char *aliases = std::getenv("PSPRECOMP_VULKAN_PREFER_TEXTURE_ALIAS_EVICTION"))
        s.prefer_shared_texture_eviction = std::strcmp(aliases, "1") == 0;
    const char *retire = std::getenv("PSPRECOMP_VULKAN_DEFER_TEXTURE_RELEASE");
    if (retire)
        s.defer_texture_release = std::strcmp(retire, "1") == 0;
    else
        s.defer_texture_release = s.performance_tuning;
    const char *reuse = std::getenv("PSPRECOMP_VULKAN_RECYCLE_TEXTURE_OBJECTS");
    if (!reuse && s.performance_tuning) reuse = "512";
    if (reuse) {
        if (std::strcmp(reuse, "1") == 0)
            s.recycle_texture_object_limit = 128u;
        else if (std::strcmp(reuse, "512") == 0)
            s.recycle_texture_object_limit = 512u;
    }
    s.packed_supported = true;
    for (auto format : {VK_FORMAT_R8G8_UINT, VK_FORMAT_R16_UINT,
                        VK_FORMAT_R16G16_SINT, VK_FORMAT_R16_SINT}) {
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(s.physical, format, &properties);
        s.packed_supported &= (properties.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
    }
    s.uniform_alignment =
        std::max<VkDeviceSize>(16, selected.limits.minUniformBufferOffsetAlignment);
    if (s.output_width > selected.limits.maxImageDimension2D ||
        s.output_height > selected.limits.maxImageDimension2D)
        throw std::runtime_error("Output resolution exceeds Vulkan device limits");
    vkGetPhysicalDeviceMemoryProperties(s.physical, &s.memory_properties);
    VkFormatProperties color_support{}, depth_support{};
    vkGetPhysicalDeviceFormatProperties(s.physical, kColor, &color_support);
    vkGetPhysicalDeviceFormatProperties(s.physical, kDepth, &depth_support);
    if (!(color_support.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ||
        !(depth_support.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
        throw std::runtime_error("Required Vulkan color/depth formats are unsupported");
    if ((s.fxaa || s.fsr) && !(color_support.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
        throw std::runtime_error("Vulkan postprocessing requires RGBA8 storage images");
    check(vkEnumerateDeviceExtensionProperties(s.physical, nullptr, &count, nullptr),
          "vkEnumerateDeviceExtensionProperties");
    extensions.resize(count);
    check(vkEnumerateDeviceExtensionProperties(s.physical, nullptr, &count, extensions.data()),
          "vkEnumerateDeviceExtensionProperties");
    enabled.clear();
    if (extension(extensions, "VK_KHR_portability_subset"))
        enabled.push_back("VK_KHR_portability_subset");
    float priority = 1;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = s.queue_family;
    qi.queueCount = 1;
    qi.pQueuePriorities = &priority;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    VkPhysicalDeviceFeatures available{}, features{};
    vkGetPhysicalDeviceFeatures(s.physical, &available);
    const auto motion = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    const auto blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    VkFormatProperties rg16{}, r8{};
    vkGetPhysicalDeviceFormatProperties(s.physical, VK_FORMAT_R16G16_SFLOAT, &rg16);
    vkGetPhysicalDeviceFormatProperties(s.physical, VK_FORMAT_R8_UNORM, &r8);
    const bool temporal_device = available.shaderStorageImageExtendedFormats &&
        (rg16.optimalTilingFeatures & motion) == motion &&
        (r8.optimalTilingFeatures & motion) == motion &&
        (color_support.optimalTilingFeatures & (motion | blit | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)) ==
            (motion | blit | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) &&
        (depth_support.optimalTilingFeatures & (blit | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) ==
            (blit | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
    const bool ngx_device_ready = ngx_instance_ready && selected.vendorID == 0x10de && temporal_device &&
        s.dlss.sdk->extensions(s.instance, s.physical, ngx_device) && append_required(ngx_device);
    const bool fsr_device_ready = VCS_HAS_FSR_SDK && app.apiVersion >= VK_API_VERSION_1_2 &&
        selected.apiVersion >= VK_API_VERSION_1_2 && temporal_device;
#if VCS_HAS_FSR_SDK
    VkPhysicalDeviceVulkan12Features enabled12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    if (fsr_device_ready && s.dlss.fsr_requested) {
        VkPhysicalDeviceVulkan12Features available12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceFeatures2 queried{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &available12};
        vkGetPhysicalDeviceFeatures2(s.physical, &queried);
        enabled12.shaderFloat16 = available12.shaderFloat16;
        enabled12.shaderInt8 = available12.shaderInt8;
        features.shaderStorageImageWriteWithoutFormat = available.shaderStorageImageWriteWithoutFormat;
        features.shaderStorageImageReadWithoutFormat = available.shaderStorageImageReadWithoutFormat;
        di.pNext = &enabled12;
    }
#endif
    std::uint32_t queue_count{};
    vkGetPhysicalDeviceQueueFamilyProperties(s.physical, &queue_count, nullptr);
    std::vector<VkQueueFamilyProperties> queues(queue_count);
    vkGetPhysicalDeviceQueueFamilyProperties(s.physical, &queue_count, queues.data());
#ifdef _WIN32
    VkFormatProperties flow_support{};
    vkGetPhysicalDeviceFormatProperties(s.physical, VK_FORMAT_R16G16B16A16_SFLOAT, &flow_support);
    const auto generation_color = motion | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    s.report.frame_generation_available = available.shaderStorageImageExtendedFormats &&
        (queues[s.queue_family].queueFlags & VK_QUEUE_COMPUTE_BIT) &&
        (flow_support.optimalTilingFeatures & motion) == motion &&
        (color_support.optimalTilingFeatures & generation_color) == generation_color;
#endif
    features.shaderStorageImageExtendedFormats = ngx_device_ready || s.report.frame_generation_available ||
        (fsr_device_ready && s.dlss.fsr_requested);
    features.samplerAnisotropy = available.samplerAnisotropy && s.anisotropy > 1.0f;
    s.anisotropy = features.samplerAnisotropy
        ? std::clamp(s.anisotropy, 1.0f, selected.limits.maxSamplerAnisotropy) : 1.0f;
    di.pEnabledFeatures = &features;
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = enabled.size();
    di.ppEnabledExtensionNames = enabled.data();
    check(vkCreateDevice(s.physical, &di, nullptr, &s.device), "vkCreateDevice");
    vkGetDeviceQueue(s.device, s.queue_family, 0, &s.queue);
    s.report.dlss_available = ngx_device_ready && (s.dlss.requested ?
        s.dlss.sdk->initialize(s.instance, s.physical, s.device, vkGetInstanceProcAddr, vkGetDeviceProcAddr, nullptr) :
        s.dlss.sdk->supported(s.instance, s.physical));
    s.dlss.active = s.dlss.requested && s.report.dlss_available;
    if (fsr_device_ready) {
        auto fsr = std::make_unique<VulkanFsr>();
        s.report.fsr_temporal_available = fsr->initialize(s.physical, s.device, s.dlss.fsr_requested,
            s.width, s.height, s.output_width, s.output_height);
        if (s.dlss.fsr_requested && s.report.fsr_temporal_available) {
            s.dlss.fsr = std::move(fsr);
            s.dlss.active = true;
        }
    }
    if (s.dlss.requested)
        std::cerr << "[DLSS] capability instance=" << ngx_instance_ready << " device=" << ngx_device_ready
                  << " NGX=" << s.report.dlss_available << '\n';
    s.report.device_created = true;
    s.report.graphics_queue_family = s.queue_family;
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = s.queue_family;
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    check(vkCreateCommandPool(s.device, &pi, nullptr, &s.commands), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ca.commandPool = s.commands;
    ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ca.commandBufferCount = 1;
    check(vkAllocateCommandBuffers(s.device, &ca, &s.command), "vkAllocateCommandBuffers");
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    check(vkCreateFence(s.device, &fi, nullptr, &s.fence), "vkCreateFence");
    if (const char *timing = std::getenv("PSPRECOMP_GPU_TIMING_DIAG"); timing && *timing && std::strcmp(timing, "0") != 0) {
        s.timing_diagnostic = true;
#ifdef _WIN32
        initialize_local_video_memory(s, selected_adapter->luid, selected_adapter->device_node_mask);
#endif
        const auto timestamp_bits = queues[s.queue_family].timestampValidBits;
        VkQueryPoolCreateInfo queries{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        queries.queryType = VK_QUERY_TYPE_TIMESTAMP;
        queries.queryCount = 2;
        if (timestamp_bits != 0 && selected.limits.timestampPeriod > 0.0f &&
            vkCreateQueryPool(s.device, &queries, nullptr, &s.execution_queries) == VK_SUCCESS) {
            s.execution_tick_ns = selected.limits.timestampPeriod;
            s.execution_timestamp_mask = std::numeric_limits<std::uint64_t>::max() >> (64u - timestamp_bits);
        } else {
            s.execution_queries = VK_NULL_HANDLE;
            std::fprintf(stderr, "[gpu-execution] unavailable\n");
        }
    }
    std::array<VkDescriptorPoolSize, 4> sizes{{{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 65545},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 7}}};
    VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dp.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dp.maxSets = 65543;
    dp.poolSizeCount = sizes.size();
    dp.pPoolSizes = sizes.data();
    check(vkCreateDescriptorPool(s.device, &dp, nullptr, &s.descriptors), "vkCreateDescriptorPool");
    VkDescriptorSetLayoutBinding tb{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                    VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 1;
    li.pBindings = &tb;
    check(vkCreateDescriptorSetLayout(s.device, &li, nullptr, &s.texture_layout),
          "vkCreateDescriptorSetLayout(texture)");
    VkDescriptorSetLayoutBinding ub{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1,
                                    VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                                    nullptr};
    li.pBindings = &ub;
    check(vkCreateDescriptorSetLayout(s.device, &li, nullptr, &s.uniform_layout),
          "vkCreateDescriptorSetLayout(uniform)");
    std::array<VkDescriptorSetLayoutBinding,2> mb{{
        {0,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_VERTEX_BIT,nullptr},
        {1,VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,1,VK_SHADER_STAGE_VERTEX_BIT,nullptr}}};
    li.bindingCount=mb.size();li.pBindings=mb.data();
    check(vkCreateDescriptorSetLayout(s.device,&li,nullptr,&s.model_layout),"vkCreateDescriptorSetLayout(model)");
    std::array<VkDescriptorSetLayout, 3> layouts{s.texture_layout, s.uniform_layout, s.model_layout};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = layouts.size();
    pli.pSetLayouts = layouts.data();
    check(vkCreatePipelineLayout(s.device, &pli, nullptr, &s.pipeline_layout),
          "vkCreatePipelineLayout");
    create_buffer(s.arena, kArenaBytes,
                  VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    s.max_raw_bytes=selected.limits.maxStorageBufferRange;
    create_buffer(s.raw_buffer,std::min<VkDeviceSize>(1024*1024,s.max_raw_bytes),VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    // CPU reads need cached memory. RADV's first coherent host-visible type
    // can be write-combined: reading a 1280x725 frame from it takes ~31 ms on
    // Deck. Keep coherence (and the existing fence/barrier synchronization),
    // preferring a cached type when available. Upload buffers keep their policy.
    const auto readback_size = VkDeviceSize(s.output_width) * s.output_height * 4;
    create_buffer(s.readback[0], readback_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                  VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    const char *mapped = std::getenv("PSPRECOMP_VULKAN_MAPPED_FRAME_READBACK");
    if (!mapped && s.performance_tuning) mapped = "1";
    if (mapped && std::strcmp(mapped, "1") == 0) {
        try {
            create_buffer(s.readback[1], readback_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
            std::cerr << "[Vulkan] mapped frame readback enabled\n";
        } catch (const std::exception &error) {
            destroy_buffer(s.readback[1]);
            std::cerr << "[Vulkan] mapped frame readback unavailable: " << error.what() << '\n';
        }
    }
    if (s.fxaa || s.fsr) create_postprocess();
    if (s.dlss.active) create_motion_pipeline();
    if (s.generation.requested && s.report.frame_generation_available) {
        try {
            create_frame_generation(s);
        } catch (const std::exception &e) {
            std::cerr << "[frame-generation] disabled: " << e.what() << '\n';
            destroy_frame_generation(s);
            s.report.frame_generation_available = false;
        }
    }
    VkDescriptorSetAllocateInfo ua{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ua.descriptorPool = s.descriptors;
    ua.descriptorSetCount = 1;
    ua.pSetLayouts = &s.uniform_layout;
    check(vkAllocateDescriptorSets(s.device, &ua, &s.uniform_set),
          "vkAllocateDescriptorSets(uniform)");
    VkDescriptorBufferInfo bi{s.arena.buffer, 0, sizeof(Uniform)};
    VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wr.dstSet = s.uniform_set;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    wr.descriptorCount = 1;
    wr.pBufferInfo = &bi;
    vkUpdateDescriptorSets(s.device, 1, &wr, 0, nullptr);
    ua.pSetLayouts=&s.model_layout;
    check(vkAllocateDescriptorSets(s.device,&ua,&s.model_set),"vkAllocateDescriptorSets(model)");
    update_model_descriptors();
    std::array<VkAttachmentDescription, 2> attachments{};
    attachments[0].format = kColor;
    attachments[1].format = kDepth;
    for (auto &a : attachments) {
        a.samples = VK_SAMPLE_COUNT_1_BIT;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    }
    attachments[0].initialLayout = attachments[0].finalLayout =
        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachments[1].initialLayout = attachments[1].finalLayout =
        VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference color{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        depth{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &color;
    sub.pDepthStencilAttachment = &depth;
    std::array<VkSubpassDependency, 2> deps{};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                           VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                           VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    deps[0].dstAccessMask =
        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = deps[0].dstStageMask;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    deps[1].srcAccessMask = deps[0].dstAccessMask;
    deps[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    VkRenderPassCreateInfo ri{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    ri.attachmentCount = 2;
    ri.pAttachments = attachments.data();
    ri.subpassCount = 1;
    ri.pSubpasses = &sub;
    ri.dependencyCount = deps.size();
    ri.pDependencies = deps.data();
    check(vkCreateRenderPass(s.device, &ri, nullptr, &s.render_pass), "vkCreateRenderPass");
    auto shader = [&](const std::uint32_t *code, std::size_t bytes, VkShaderModule &out) {
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = bytes;
        ci.pCode = code;
        check(vkCreateShaderModule(s.device, &ci, nullptr, &out), "vkCreateShaderModule");
    };
    shader(psp_ge_vert_spv, sizeof(psp_ge_vert_spv), s.vertex_shader);
    if (s.packed_supported)
        shader(psp_ge_packed_vert_spv, sizeof(psp_ge_packed_vert_spv), s.packed_vertex_shader);
    shader(psp_ge_model_vert_spv, sizeof(psp_ge_model_vert_spv), s.model_vertex_shader);
    shader(psp_ge_frag_spv, sizeof(psp_ge_frag_spv), s.fragment_shader);
    begin_commands();
    s.white = create_image(1, 1);
    std::array<std::byte, 4> white{std::byte{255}, std::byte{255}, std::byte{255}, std::byte{255}};
    upload(*s.white, white);
    submit(Submission::Setup);
    s.report.message =
        std::string(selected.deviceName) + "; Vulkan GPU GE, final-frame readback to SDL";
    s.report.loader_opened = s.report.transfer_buffer_created = s.report.transfer_memory_mapped =
        s.report.command_pool_created = s.report.shader_modules_created = true;
    s.report.offscreen_width = s.width;
    s.report.offscreen_height = s.height;
    s.report.presentation_width = s.output_width;
    s.report.presentation_height = s.output_height;
    if (s.fxaa) s.report.message += "; FXAA";
    if (s.dlss.fsr) s.report.message += std::string("; AMD FSR ") + s.dlss.fsr->version();
    else if (s.dlss.active) s.report.message += "; NVIDIA DLSS Super Resolution";
    else if (s.fsr) s.report.message += "; AMD FSR 1";
    if (s.generation.active) s.report.message += "; Vulkan frame generation 2x";
    s.report.upload_capacity_bytes = kArenaBytes;
    s.report.active = GeGpuBackendKind::Vulkan;
    s.enabled = true;
}
void destroy_backend() {
    auto &s = state();
    if (s.device) {
        if (vkDeviceWaitIdle(s.device) == VK_SUCCESS) report_gpu_execution(s);
        s.targets.clear();
        s.textures.clear();
        s.texture_lookups={};
        s.shared_images.clear();
        s.shared_replacements.clear();
        s.inflight_images.clear();
        drain_retired_textures(s, s.report.vulkan_retired_texture_count);
        s.white.reset();
        s.post_aa.reset();
        s.post_upscaled.reset();
        s.post_sharpened.reset();
        destroy_frame_generation(s);
        s.temporal.color.reset();
        s.temporal.depth.reset();
        destroy_buffer(s.temporal.probe);
        auto &dlss = s.dlss;
        dlss.sdk.reset();
        dlss.fsr.reset();
        dlss.scene.reset();
        dlss.compositions.clear();
        dlss.history = {};
        dlss.motion.reset();
        dlss.bias.reset();
        if (dlss.pipeline) vkDestroyPipeline(s.device, dlss.pipeline, nullptr);
        if (dlss.pipeline_layout) vkDestroyPipelineLayout(s.device, dlss.pipeline_layout, nullptr);
        if (dlss.layout) vkDestroyDescriptorSetLayout(s.device, dlss.layout, nullptr);
        if (dlss.sampler) vkDestroySampler(s.device, dlss.sampler, nullptr);
        if (s.post_pipeline) vkDestroyPipeline(s.device, s.post_pipeline, nullptr);
        if (s.post_pipeline_layout) vkDestroyPipelineLayout(s.device, s.post_pipeline_layout, nullptr);
        if (s.post_layout) vkDestroyDescriptorSetLayout(s.device, s.post_layout, nullptr);
        if (s.post_sampler) vkDestroySampler(s.device, s.post_sampler, nullptr);
        for (auto [key, p] : s.pipelines)
            vkDestroyPipeline(s.device, p, nullptr);
        for (auto [key, p] : s.samplers)
            vkDestroySampler(s.device, p, nullptr);
        if (s.vertex_shader)
            vkDestroyShaderModule(s.device, s.vertex_shader, nullptr);
        if (s.packed_vertex_shader)
            vkDestroyShaderModule(s.device, s.packed_vertex_shader, nullptr);
        if (s.model_vertex_shader) vkDestroyShaderModule(s.device,s.model_vertex_shader,nullptr);
        if (s.fragment_shader)
            vkDestroyShaderModule(s.device, s.fragment_shader, nullptr);
        if (s.pipeline_layout)
            vkDestroyPipelineLayout(s.device, s.pipeline_layout, nullptr);
        if (s.descriptors)
            vkDestroyDescriptorPool(s.device, s.descriptors, nullptr);
        if (s.texture_layout)
            vkDestroyDescriptorSetLayout(s.device, s.texture_layout, nullptr);
        if (s.uniform_layout)
            vkDestroyDescriptorSetLayout(s.device, s.uniform_layout, nullptr);
        if(s.model_layout) vkDestroyDescriptorSetLayout(s.device,s.model_layout,nullptr);
        destroy_buffer(s.raw_buffer);
        if (s.render_pass)
            vkDestroyRenderPass(s.device, s.render_pass, nullptr);
        destroy_buffer(s.arena);
        for (auto &buffer : s.readback) destroy_buffer(buffer);
        if (s.execution_queries)
            vkDestroyQueryPool(s.device, s.execution_queries, nullptr);
        if (s.fence)
            vkDestroyFence(s.device, s.fence, nullptr);
        if (s.commands)
            vkDestroyCommandPool(s.device, s.commands, nullptr);
        s.texture_memory_pages = {};
        vkDestroyDevice(s.device, nullptr);
    }
    if (s.instance)
        vkDestroyInstance(s.instance, nullptr);
    s = State{};
}
} // namespace

bool initialize_vulkan_backend(const VulkanBackendConfiguration &configuration,
                               std::string &error) {
    auto &s = state();
    destroy_backend();
    if (const char *value = std::getenv("PSPRECOMP_VULKAN_STATE_CACHE"))
        s.cache_commands = std::strcmp(value, "0") != 0;
    if (const char *value = std::getenv("PSPRECOMP_GE_GPU_RAW_MODEL"))
        s.raw_enabled = std::strcmp(value, "0") != 0;
    if (const char *value=std::getenv("PSPRECOMP_GE_GPU_RAW_MODEL_CONTROL")) s.raw_control_path=value;
    s.report.requested =
        configuration.enabled ? GeGpuBackendKind::Vulkan : GeGpuBackendKind::Software;
    if (!configuration.enabled) {
        s.report.message = "Software PSP GE rasterizer";
        return true;
    }
    try {
        s.width = configuration.width;
        s.height = configuration.height;
        s.output_width = configuration.output_width ? configuration.output_width : s.width;
        s.output_height = configuration.output_height ? configuration.output_height : s.height;
        s.fxaa = configuration.fxaa;
        s.dlss.preset = static_cast<int>(configuration.dlss);
        s.dlss.requested = configuration.dlss != DlssQuality::Off;
        s.dlss.fsr_requested = !s.dlss.requested && configuration.fsr_temporal;
        s.generation.requested = configuration.frame_generation;
        const char *temporal = std::getenv("VCS_VULKAN_TEMPORAL_DIAGNOSTICS");
        s.temporal.enabled = configuration.temporal_diagnostics || (temporal && std::strcmp(temporal, "1") == 0);
        s.fsr = s.output_width != s.width || s.output_height != s.height;
        if (s.output_width < s.width || s.output_height < s.height)
            throw std::runtime_error("FSR 1 output must be at least the internal resolution");
        s.texture_cache_entries = configuration.texture_cache_entries;
        s.texture_cache_bytes = VkDeviceSize(configuration.texture_cache_mb) * 1024u * 1024u;
        s.anisotropy = static_cast<float>(configuration.anisotropic_filtering);
        s.async_readback = configuration.async_readback;
        s.performance_tuning = configuration.performance_tuning;
#ifdef _WIN32
        const char *async_hd = std::getenv("PSPRECOMP_VULKAN_ASYNC_HD");
        s.async_hd = vcs_configuration().texture_replacements &&
            (!async_hd || std::strcmp(async_hd, "0") != 0);
#endif
        if (!s.width || !s.height)
            throw std::runtime_error("Vulkan target size must be positive");
        create_backend();
        std::cout << "[Vulkan] " << s.report.message << "; validation="
                  << (s.validation ? "on" : "off") << "; anisotropy=" << s.anisotropy
                  << "x; async_readback=" << s.async_readback << '\n';
        return true;
    } catch (const std::exception &e) {
        error = e.what();
        destroy_backend();
        return false;
    }
}
bool initialize_ge_gpu_backend(std::string &error) {
    const auto &rendering = vcs_configuration().rendering;
    bool enabled = rendering.backend == RenderingBackend::Vulkan;
    if (const char *mode = std::getenv("PSPRECOMP_GE_BACKEND"))
        enabled = std::string(mode) == "vulkan";
    if (enabled && rendering.msaa != 1) {
        error = "Vulkan GE currently requires MSAA=1";
        return false;
    }
    const auto size = resolve_internal_resolution(rendering);
    VulkanBackendConfiguration configuration;
    configuration.enabled = enabled;
    configuration.performance_tuning = rendering.performance_tuning;
    configuration.width = size.width;
    configuration.height = size.height;
    configuration.texture_cache_entries = rendering.texture_cache_entries;
    configuration.texture_cache_mb = rendering.texture_cache_mb;
    configuration.anisotropic_filtering = rendering.anisotropic_filtering;
    configuration.fxaa = rendering.smaa;
    configuration.dlss = rendering.dlss;
    configuration.fsr_temporal = rendering.fsr_temporal != Fsr1Quality::Off;
    configuration.frame_generation = rendering.frame_generation;
    if (enabled && (rendering.fsr1 != Fsr1Quality::Off || configuration.fsr_temporal ||
                    rendering.dlss != DlssQuality::Off)) {
        auto display = vcs_configuration().display;
#ifdef _WIN32
        if (display.fullscreen) display.resolution_mode = DisplayResolutionMode::Desktop;
#endif
        const auto output = resolve_display_surface_dimensions(display);
        if (output.width <= 480u || output.height <= 272u) {
            error = "Selecione uma resolução de saída maior que 480 × 272 para usar o upscaling.";
            return false;
        }
        const float ratio = rendering.dlss == DlssQuality::Balanced ? 1.724f :
                            rendering.dlss == DlssQuality::Quality ? 1.5f :
                            rendering.dlss == DlssQuality::UltraQuality ? 1.0f :
                            rendering.fsr_temporal == Fsr1Quality::Balanced ? 1.7f :
                            rendering.fsr_temporal == Fsr1Quality::Quality ? 1.5f :
                            rendering.fsr_temporal == Fsr1Quality::UltraQuality ? 1.3f :
                            rendering.fsr1 == Fsr1Quality::Balanced ? 1.7f :
                            rendering.fsr1 == Fsr1Quality::Quality ? 1.5f : 1.3f;
        configuration.output_width = output.width;
        configuration.output_height = output.height;
        configuration.width = std::max(480u, static_cast<std::uint32_t>(output.width / ratio + 0.5f));
        configuration.height = std::max(272u, static_cast<std::uint32_t>(output.height / ratio + 0.5f));
    }
    configuration.async_readback = true;
    if (const char *value = std::getenv("PSPRECOMP_VULKAN_ASYNC"))
        configuration.async_readback = *value && std::strcmp(value, "0") != 0;
    return initialize_vulkan_backend(configuration, error);
}

void shutdown_ge_gpu_backend() noexcept { destroy_backend(); }
void shutdown_ge_gpu_backend_for_exit() noexcept { shutdown_ge_gpu_backend(); }
bool ge_gpu_backend_active() noexcept { return state().enabled; }
bool ge_gpu_backend_transfer_ready() noexcept { return state().enabled; }
bool ge_gpu_backend_graphics_ready() noexcept { return state().enabled; }
void ge_gpu_backend_record_draw(const GeGpuDrawDescriptor &d) noexcept {
    auto &s = state();
    if (!s.enabled)
        return;
    try {
        ++s.report.draw_calls;
        s.report.vertices += d.vertex_count;
        if (d.texture_enabled)
            ++s.report.textured_draw_calls;
        auto address = d.framebuffer_address & address_mask;
        if (d.framebuffer_stride || address == s.display) {
            auto &t = target_for(address);
            if (address == s.display) {
                t.logical_width = 480;
                t.logical_height = 272;
            } else {
                t.logical_width =
                    std::max(t.logical_width, d.framebuffer_stride
                                                  ? d.framebuffer_stride
                                                  : std::uint32_t(std::max(1, d.scissor_x1 + 1)));
                t.logical_height =
                    std::max(t.logical_height, std::uint32_t(std::max(1, d.scissor_y1 + 1)));
            }
        }
        if (is_feedback(d)) {
            auto &t = target_for(d.texture_address);
            if ((d.texture_address & address_mask) != s.display) {
                if (d.texture_width)
                    t.logical_width = d.texture_width;
                if (d.texture_height)
                    t.logical_height = d.texture_height;
            }
        }
        s.report.framebuffer_targets_observed = s.targets.size();
    } catch (const std::exception &e) {
        fail("record draw", e);
    }
}
void ge_gpu_backend_observe_camera(const std::array<float, 12> &view,
                                   const std::array<float, 16> &projection,
                                   const std::array<float, 6> &viewport, const std::array<float, 3> &,
                                   const GeGpuDrawDescriptor &draw, std::uint32_t weight,
                                   const std::array<float, 2> &depth_viewport) noexcept {
    auto &s = state();
    auto &capture = s.temporal;
    if ((!capture.enabled && !s.dlss.active) || !weight || draw.through || draw.clear_mode || !draw.depth_test_enabled ||
        (projection[3] == 0.0f && projection[7] == 0.0f && projection[11] == 0.0f))
        return;
    const auto target = draw.framebuffer_address & address_mask;
    const auto candidates = std::span(capture.cameras).first(capture.camera_count);
    for (auto &candidate : candidates) {
        if (candidate.target == target && candidate.view == view &&
            candidate.projection == projection && candidate.viewport == viewport &&
            candidate.depth_viewport == depth_viewport) {
            candidate.weight += weight;
            return;
        }
    }
    const auto finite = [](float value) { return std::isfinite(value); };
    if (capture.camera_count < capture.cameras.size() &&
        std::all_of(view.begin(), view.end(), finite) &&
        std::all_of(projection.begin(), projection.end(), finite) &&
        std::all_of(viewport.begin(), viewport.end(), finite) &&
        std::all_of(depth_viewport.begin(), depth_viewport.end(), finite))
        capture.cameras[capture.camera_count++] = {view, projection, viewport, depth_viewport, target, weight};
}
bool ge_gpu_backend_stage_vertices(const GeGpuDrawDescriptor &,
                                   std::span<const GeGpuVertex>) noexcept {
    return state().enabled;
}
void ge_gpu_backend_prepare_texture_keys(GeGpuDrawDescriptor &d) noexcept {
    d.texture_cache_key_hint = d.texture_image_key_hint = 0;
    if(d.texture_enabled) d.texture_cache_key_hint = texture_key(d);
    // Image sharing is consulted only when pixels need uploading/adopting.
    // Leave its key lazy; ordinary cache hits should not hash the same 50+
    // identity fields a second time just to discard the result.
}
bool ge_gpu_backend_is_framebuffer_feedback_texture(const GeGpuDrawDescriptor &d) noexcept {
    return state().enabled && is_feedback(d);
}
bool ge_gpu_backend_texture_signature_needed(const GeGpuDrawDescriptor &d) noexcept {
    auto &s = state();
    if (!s.enabled || is_feedback(d))
        return false;
    const auto *texture=find_texture(texture_key(d));
    return !texture || texture->checked_epoch!=s.epoch;
}
static bool hd_budget_available(const State &s) noexcept {
    return s.hd_uploads < kHdImagesPerFrame && s.hd_bytes < kHdBytesPerFrame &&
        (!s.hd_uploads || std::chrono::steady_clock::now() - s.first_hd_upload < kHdPromotionWindow);
}
bool ge_gpu_backend_texture_needed(const GeGpuDrawDescriptor &d) noexcept {
    auto &s = state();
    if (!s.enabled || !d.texture_enabled || is_feedback(d))
        return false;
    ++s.report.texture_decode_requests;
    auto *texture=find_texture(texture_key(d));
    if (!texture)
        return true;
    const bool first_use = texture->checked_epoch != s.epoch;
    texture->checked_epoch = texture->used_epoch = s.epoch;
    // Zero means the frontend omitted hashing: this entry was already checked
    // in this display interval. It is not a new content hash. Comparing it to
    // the cached hash caused an unchanged texture to be decoded/uploaded again
    // on the second draw, and again on the first draw of every following frame.
    if (d.texture_content_signature != 0 && texture->signature != d.texture_content_signature) {
        texture->pending_replacement = texture->retry_epoch = 0;
        return true;
    }
    // Only retry on a fresh signature. Later draws in this interval omit it.
    const bool needed = (!texture->image && texture->pending.empty()) ||
        (first_use && texture->retry_epoch && texture->retry_epoch <= s.epoch &&
         texture->signature == d.texture_content_signature && hd_budget_available(s));
    if (!needed) ++s.report.texture_cache_hits;
    return needed;
}
bool ge_gpu_backend_adopt_shared_texture(const GeGpuDrawDescriptor &d) noexcept {
    auto &s = state();
    if (!s.enabled || is_feedback(d))
        return false;
    const bool replacement = d.texture_replacement_id != 0;
    // The frontend tries sharing before consulting the replacement pack.
    // Re-adopting the fallback on a retry would hide a ready HD image forever.
    if (s.async_hd && !replacement) {
        const auto *cached = find_texture(texture_key(d));
        if (cached && cached->pending_replacement && cached->signature == d.texture_content_signature)
            return false;
    }
    const auto key = replacement ? d.texture_replacement_id :
        mix(d.texture_image_key_hint ? d.texture_image_key_hint : image_key(d), d.texture_content_signature);
    auto &images = replacement ? s.shared_replacements : s.shared_images;
    auto found = images.find(key);
    if (found == images.end())
        return false;
    auto image = found->second.lock();
    if (!image || image->retired)
        return false;
    const auto texture_identity=texture_key(d);
    auto &t = s.textures[texture_identity];
    remember_texture(texture_identity,t);
    set_texture_image(t, image);
    t.width = image->width;
    t.height = image->height;
    t.levels = image->levels;
    clear_pending_texture(t);
    t.signature = d.texture_content_signature;
    t.share_key = key;
    t.replacement = replacement;
    t.pending_replacement = replacement ? 0 : image->pending_replacement;
    t.retry_epoch = t.pending_replacement ? s.epoch + 1 : 0;
    t.checked_epoch = t.used_epoch = s.epoch;
    ++s.report.shared_texture_images;
    return true;
}
bool ge_gpu_backend_try_texture_replacement(std::size_t bytes) noexcept {
    auto &s = state();
    if (!s.async_hd) return true;
    // A single large mip chain may occupy the whole frame to ensure progress.
    if (!hd_budget_available(s) || (s.hd_uploads && bytes > kHdBytesPerFrame - s.hd_bytes))
        return false;
    if (!s.hd_uploads) s.first_hd_upload = std::chrono::steady_clock::now();
    ++s.hd_uploads;
    s.hd_bytes += bytes;
    return true;
}
std::uint64_t ge_gpu_backend_pending_texture_replacement(const GeGpuDrawDescriptor &d) noexcept {
    const auto *t = find_texture(texture_key(d));
    return t && t->signature == d.texture_content_signature ? t->pending_replacement : 0;
}
bool ge_gpu_backend_retry_texture_replacement(const GeGpuDrawDescriptor &d, std::uint64_t id) noexcept {
    auto &s = state();
    auto *t = find_texture(texture_key(d));
    if (!s.async_hd || !id || !t || t->replacement || t->signature != d.texture_content_signature ||
        (!t->image && t->pending.empty()))
        return false;
    t->pending_replacement = id;
    t->retry_epoch = s.epoch + 3;
    return true;
}

bool ge_gpu_backend_texture_available(const GeGpuDrawDescriptor &d) noexcept {
    auto &s = state();
    if (!s.enabled)
        return false;
    if (is_feedback(d))
        return true;
    const auto *texture=find_texture(texture_key(d));
    return texture && (texture->image || !texture->pending.empty());
}
bool ge_gpu_backend_upload_decoded_texture_chain_packed(const GeGpuDrawDescriptor &d,
                                                        std::uint32_t w, std::uint32_t h,
                                                        std::uint32_t levels,
                                                        std::vector<std::byte> bytes) noexcept {
    if (!state().enabled)
        return false;
    try {
        if (!w || !h || !levels || levels > kMaxTextureMipLevels)
            return false;
        if (const char *dump_dir = std::getenv("PSPRECOMP_TEXTURE_DUMP_DIR"); dump_dir != nullptr && *dump_dir != '\0') {
            static std::uint32_t dumped = 0u;
            static std::unordered_set<std::uint64_t> seen;
            static const std::uint32_t limit = [] {
                const char *text = std::getenv("PSPRECOMP_TEXTURE_DUMP_COUNT");
                return text != nullptr ? static_cast<std::uint32_t>(std::strtoul(text, nullptr, 10)) : 8u;
            }();
            const std::uint64_t key = texture_key(d);
            if (dumped < limit && seen.insert(key).second && bytes.size() >= std::size_t(w) * h * 4u) {
                std::ostringstream name;
                name << dump_dir << "/tex_" << std::setw(3) << std::setfill('0') << dumped
                     << "_" << w << "x" << h << "_fmt" << d.texture_format
                     << "_clut" << d.clut_format << (d.texture_swizzled ? "_swz" : "_lin") << ".ppm";
                std::ofstream output(name.str(), std::ios::binary | std::ios::trunc);
                if (output) {
                    output << "P6\n" << w << ' ' << h << "\n255\n";
                    for (std::size_t offset = 0u; offset + 3u < std::size_t(w) * h * 4u; offset += 4u) {
                        const char rgb[3]{static_cast<char>(bytes[offset + 0u]),
                                          static_cast<char>(bytes[offset + 1u]),
                                          static_cast<char>(bytes[offset + 2u])};
                        output.write(rgb, sizeof(rgb));
                    }
                    if (output.good()) {
                        ++dumped;
                        std::cerr << "[texture-dump] " << name.str() << " format=" << d.texture_format
                                  << " clut_format=" << d.clut_format << " swizzled=" << d.texture_swizzled << "\n";
                    }
                }
            }
        }
        auto &s = state();
        const auto key = texture_key(d);
        auto &t = s.textures[key];
        remember_texture(key,t);
        if (t.width != w || t.height != h || t.levels != levels)
            set_texture_image(t, {});
        t.width = w;
        t.height = h;
        t.levels = levels;
        if (!t.pending_queued) {
            s.pending_texture_keys.push_back(key);
            t.pending_queued = true;
        }
        clear_pending_texture(t);
        t.pending = std::move(bytes);
        s.pending_texture_bytes += t.pending.size();
        t.signature = d.texture_content_signature;
        t.replacement = d.texture_replacement_id != 0;
        t.pending_replacement = t.retry_epoch = 0;
        t.share_key = t.replacement ? d.texture_replacement_id :
            mix(d.texture_image_key_hint ? d.texture_image_key_hint : image_key(d), d.texture_content_signature);
        t.checked_epoch = t.used_epoch = s.epoch;
        static const bool capture_last_texture = std::getenv("PSPRECOMP_CAPTURE_LAST_TEXTURE") != nullptr;
        if (capture_last_texture) {
            const auto base_bytes = std::min(t.pending.size(), std::size_t(w) * h * 4);
            s.last_texture.assign(t.pending.begin(), t.pending.begin() + base_bytes);
        }
        // Publish this signature only after its pixels have been uploaded.
        // t.image may still contain the old content (including an in-flight frame).
        s.report.last_texture_width = w;
        s.report.last_texture_height = h;
        s.report.unique_texture_keys = s.textures.size();
        return true;
    } catch (const std::exception &e) {
        fail("texture upload", e);
        return false;
    }
}
bool ge_gpu_backend_upload_decoded_texture_chain(
    const GeGpuDrawDescriptor &d, std::span<const GeGpuDecodedMipLevel> levels) noexcept {
    if (levels.empty())
        return false;
    try {
        std::vector<std::byte> data;
        for (auto &l : levels)
            data.insert(data.end(), l.rgba8.begin(), l.rgba8.end());
        return ge_gpu_backend_upload_decoded_texture_chain_packed(
            d, levels[0].width, levels[0].height, levels.size(), std::move(data));
    } catch (...) {
        return false;
    }
}
bool ge_gpu_backend_upload_decoded_texture(const GeGpuDrawDescriptor &d, std::uint32_t w,
                                           std::uint32_t h,
                                           std::span<const std::byte> bytes) noexcept {
    GeGpuDecodedMipLevel level{w, h, bytes};
    return ge_gpu_backend_upload_decoded_texture_chain(d, std::span(&level, 1));
}
bool ge_gpu_backend_copy_last_texture_rgba(std::span<std::byte> out) noexcept {
    auto &v = state().last_texture;
    if (out.size() < v.size() || v.empty())
        return false;
    std::copy(v.begin(), v.end(), out.begin());
    return true;
}
GeGpuWidescreenHud ge_gpu_backend_widescreen_hud(const GeGpuDrawDescriptor &) noexcept {
    return {};
}
void ge_gpu_backend_note_through_extent(const GeGpuDrawDescriptor &, float, float) noexcept {}
void ge_gpu_backend_accumulate_color_triangles(const GeGpuDrawDescriptor &d,
                                               std::span<const GeGpuVertex> vertices) noexcept {
    auto &s = state();
    if (!s.enabled || vertices.empty())
        return;
    try {
        Batch b;
        b.draw = d;
        b.first = s.vertices.size();
        b.count = vertices.size();
        // Screen-space submissions carry texel coordinates, including 3D
        // vertices projected on the CPU. The sampler expects normalized UVs.
        const bool normalize_uv = d.texture_enabled && d.texture_width && d.texture_height;
        for (auto v : vertices) {
            if (normalize_uv) {
                v.u /= d.texture_width;
                v.v /= d.texture_height;
            }
            s.vertices.push_back(v);
        }
        s.batches.push_back(b);
        ++s.report.game_draw_calls;
        s.report.game_triangles += vertices.size() / 3;
        s.report.game_vertices += vertices.size();
    } catch (const std::exception &e) {
        fail("accumulate triangles", e);
    }
}
namespace {
Batch hardware_batch(const GeGpuDrawDescriptor &d, const GeGpuHardwareTransform &h,
                     std::size_t vertex_count, std::span<const std::uint32_t> indices,
                     bool packed) {
    auto &s = state();
    Batch b;
    b.draw = d;
    b.hardware = true;
    b.packed = packed;
    b.transform = h;
    const auto first = packed ? s.packed_vertices.size() / 10 : s.vertices.size();
    const auto count = indices.empty() ? vertex_count : indices.size();
    if (first + vertex_count > std::size_t(std::numeric_limits<std::int32_t>::max()) ||
        count > std::numeric_limits<std::uint32_t>::max() / 3u ||
        s.indices.size() + count * 3 > std::numeric_limits<std::uint32_t>::max())
        throw std::runtime_error("GE geometry exceeds Vulkan draw addressing");
    for (auto index : indices)
        if (index >= vertex_count)
            throw std::runtime_error("Out-of-range GE vertex index");
    b.first = first;
    b.first_index = s.indices.size();
    b.count = count;
    b.indexed = !indices.empty();
    if (h.primitive == 5) {
        // Fans are not available on every MoltenVK device. Expand only the
        // small index stream; preserve the shared vertices and triangle order.
        b.indexed = true;
        auto at = [&](std::size_t i) { return indices.empty() ? std::uint32_t(i) : indices[i]; };
        for (std::size_t i = 2; i < count; ++i) {
            s.indices.push_back(at(0));
            s.indices.push_back(at(i - 1));
            s.indices.push_back(at(i));
        }
        b.count = s.indices.size() - b.first_index;
    } else {
        if (h.primitive == 4)
            b.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        else if (h.primitive != 3)
            throw std::runtime_error("Unsupported GE hardware topology");
        s.indices.insert(s.indices.end(), indices.begin(), indices.end());
    }
    return b;
}
void record_hardware_batch(const Batch &b, std::size_t vertices) {
    auto &s = state();
    s.batches.push_back(b);
    ++s.report.game_draw_calls;
    ++s.report.hw_transform_draw_calls;
    s.report.game_triangles += b.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP
        ? (b.count > 2 ? b.count - 2 : 0) : b.count / 3;
    s.report.game_vertices += vertices;
    s.report.hw_transform_vertices += vertices;
    if (b.packed) {
        ++s.packed_draws;
        s.packed_vertex_bytes += vertices * 10;
    }
}
} // namespace
void ge_gpu_backend_accumulate_hardware_triangles(const GeGpuDrawDescriptor &d,
                                                  const GeGpuHardwareTransform &h,
                                                  std::span<const GeGpuVertex> vertices,
                                                  std::span<const std::uint32_t> indices) noexcept {
    auto &s = state();
    if (!s.enabled || vertices.empty())
        return;
    try {
        const auto b = hardware_batch(d, h, vertices.size(), indices, false);
        s.vertices.insert(s.vertices.end(), vertices.begin(), vertices.end());
        record_hardware_batch(b, vertices.size());
    } catch (const std::exception &e) {
        fail("accumulate hardware triangles", e);
    }
}
bool ge_gpu_backend_accumulate_hardware_packed_0115(const GeGpuDrawDescriptor &d,
                                                    const GeGpuHardwareTransform &h,
                                                    std::span<const std::byte> vertices,
                                                    std::uint32_t count,
                                                    std::span<const std::uint32_t> indices) noexcept {
    auto &s = state();
    const auto bytes = std::size_t(count) * 10;
    if (!s.enabled || !s.packed_supported || !count || vertices.size() < bytes)
        return false;
    const auto previous_indices = s.indices.size();
    const auto previous_vertices = s.packed_vertices.size();
    try {
        const auto b = hardware_batch(d, h, count, indices, true);
        s.packed_vertices.insert(s.packed_vertices.end(), vertices.begin(), vertices.begin() + bytes);
        record_hardware_batch(b, count);
        return true;
    } catch (const std::exception &e) {
        s.indices.resize(previous_indices);
        s.packed_vertices.resize(previous_vertices);
        fail("accumulate packed vertices", e);
        return false;
    }
}
bool ge_gpu_backend_raw_model_supported() noexcept { return state().enabled && state().raw_enabled; }
bool ge_gpu_backend_accumulate_raw_model(const GeGpuDrawDescriptor &d,
    const GeGpuHardwareTransform &h,const GeGpuModelState &model,std::span<const std::byte> vertices,
    std::uint32_t count,std::span<const std::uint32_t> indices) noexcept {
    auto &s=state();
    const auto type=model.format[0],stride=model.format[1];
    const auto scalar_size=[](unsigned t) { return t==3 ? 4u : t; };
    const auto fits=[&](unsigned offset,unsigned size) { return offset<=stride && size<=stride-offset; };
    const auto tc=type&3u,color=(type>>2)&7u,normal=(type>>5)&3u,position=(type>>7)&3u,weight=(type>>9)&3u;
    if((type&0x9c0000u) || !position || model.format[3]!=((type>>14)&7u)+1u ||
        !fits(model.offsets[0],scalar_size(tc)*2) ||
        !fits(model.offsets[1],color<4?0u:(color==7?4u:2u)) ||
        !fits(model.offsets[2],scalar_size(normal)*3) ||
        !fits(model.offsets[3],scalar_size(position)*3) ||
        !fits(0,scalar_size(weight)*model.format[3])) return false;
    // Word loads in the shader require f32 and RGBA8888 components, and each
    // subsequent record containing them, to retain their PSP four-byte alignment.
    if((tc==3 && model.offsets[0]%4) || (color==7 && model.offsets[1]%4) ||
        (normal==3 && model.offsets[2]%4) || (position==3 && model.offsets[3]%4) ||
        ((tc==3 || color==7 || normal==3 || position==3 || weight==3) && stride%4)) return false;
    const auto bytes=std::size_t(count)*stride;
    const auto start=(s.raw_vertices.size()+3u)&~std::size_t(3u);
    const auto end=(start+bytes+3u)&~std::size_t(3u);
    if(!ge_gpu_backend_raw_model_supported() || !count || !model.format[1] || vertices.size()<bytes || end>s.max_raw_bytes) return false;
    const auto old_indices=s.indices.size(),old_vertices=s.raw_vertices.size(),old_models=s.models.size();
    try {
        auto b=hardware_batch(d,h,count,indices,false);
        b.raw=true;b.first=0;b.model_index=s.models.size();
        auto snapshot=model;snapshot.format[2]=start;
        s.models.push_back(snapshot);
        s.raw_vertices.resize(end);
        std::memcpy(s.raw_vertices.data()+start,vertices.data(),bytes);
        record_hardware_batch(b,count);
        ++s.report.raw_model_draw_calls;s.report.raw_model_vertices+=count;
        s.frame_raw_vertices+=count;
        return true;
    } catch(const std::exception &e) {
        s.indices.resize(old_indices);s.raw_vertices.resize(old_vertices);s.models.resize(old_models);
        fail("accumulate raw model",e);return false;
    }
}
void ge_gpu_backend_set_native_window(void *) noexcept {}
void ge_gpu_backend_set_display_framebuffer(std::uint32_t address) noexcept {
    state().display = address & address_mask;
}

bool ge_gpu_backend_finish_color_frame(std::uint64_t vblank) noexcept {
    auto &s = state();
    if (!s.enabled)
        return false;
#ifdef _WIN32
    if (s.memory_diagnostic && vblank % 60u == 0u) report_local_video_memory(s, vblank);
#endif
    try {
        using Clock = std::chrono::steady_clock;
        const auto add_time = [&](std::uint64_t &total, Clock::time_point start) {
            if (s.timing_diagnostic)
                total += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
        };
        if(!s.raw_control_path.empty() && s.epoch%60==0) {
            int enabled=-1;std::ifstream input(s.raw_control_path);input>>enabled;
            if((enabled==0 || enabled==1) && s.raw_enabled!=bool(enabled)) {
                s.raw_enabled=bool(enabled);
                std::cerr<<"[Vulkan raw model] enabled="<<enabled<<" vblank="<<vblank<<'\n';
            }
        }
        bool previous_ready = false;
        // Wait at the following GE boundary, after the CPU has prepared the
        // next frame. Never reset the arena or retire in-flight images sooner.
        if (s.pending_submission) {
            const auto waiting = std::chrono::steady_clock::now();
            check(vkWaitForFences(s.device, 1, &s.fence, VK_TRUE, 10'000'000'000ull), "vkWaitForFences");
            const auto completed = std::chrono::steady_clock::now();
            s.wait_ms += std::chrono::duration<double, std::milli>(completed-waiting).count();
            if (s.timing_diagnostic) {
                ++s.report.perf_wait_for_frame_calls;
                s.report.perf_wait_for_frame_ns +=
                    std::chrono::duration_cast<std::chrono::nanoseconds>(completed - waiting).count();
                s.report.perf_wait_for_frame_source_vblank = s.pending_vblank;
            }
            s.pending_submission = false;
            report_temporal_scene();
            previous_ready = s.pending_frame;
            if (previous_ready) {
                publish_frame_readback(s);
                complete_midpoint(s, s.pending_vblank);
                s.readback_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now()-completed).count();
                s.owned = s.pending_display;
                s.report.presented_framebuffer_target = s.pending_display;
                s.report.game_frame_vblank = s.pending_vblank;
            }
            s.pending_frame = false;
            const auto release_started = s.timing_diagnostic ? Clock::now() : Clock::time_point{};
            s.inflight_images.clear();
            add_time(s.report.perf_vulkan_inflight_release_ns, release_started);
            report_gpu_execution(s);
        }
        drain_retired_textures(s, 32u, true);
        if (s.batches.empty()) {
            s.temporal.camera_count = 0;
            return previous_ready;
        }
        // sceDisplaySetFrameBuf can select a back buffer after its GE draws
        // were collected. While offscreen, that buffer may have been sampled
        // as a padded 512x512 texture. Neither texture dimensions nor memory
        // stride define the visible screen: restore 480x272 before emitting
        // viewport/scissor/transform state for the newly selected buffer.
        if (auto found = s.targets.find(s.display); found != s.targets.end()) {
            found->second->logical_width = 480;
            found->second->logical_height = 272;
        }
        const auto frame_started = std::chrono::steady_clock::now();
        std::vector<std::shared_ptr<Image>> recyclable;
        const bool recycle_for_pending_upload = s.recycle_texture_object_limit != 0u &&
            std::any_of(s.pending_texture_keys.begin(), s.pending_texture_keys.end(), [&](std::uint64_t key) {
                const auto texture = s.textures.find(key);
                return texture != s.textures.end() && !texture->second.pending.empty();
            });
        prune_caches(recyclable, recycle_for_pending_upload);
        add_time(s.report.perf_vulkan_cache_prune_ns, frame_started);
        const VkDeviceSize uniform_stride =
            (sizeof(Uniform) + s.uniform_alignment - 1u) & ~(s.uniform_alignment - 1u);
        const VkDeviceSize model_stride=(sizeof(GeGpuModelState)+s.uniform_alignment-1u)&~(s.uniform_alignment-1u);
        const VkDeviceSize geometry_bytes = s.vertices.size() * sizeof(GeGpuVertex) +
            s.packed_vertices.size() + s.indices.size() * sizeof(std::uint32_t) +
            s.batches.size() * uniform_stride + s.models.size()*model_stride + 2*s.uniform_alignment + 48u;
        VkDeviceSize largest_upload = 4;
        for (const auto key : s.pending_texture_keys)
            if (const auto it = s.textures.find(key); it != s.textures.end())
                largest_upload = std::max(largest_upload, VkDeviceSize(it->second.pending.size()));
        const auto required_arena = std::max(geometry_bytes, largest_upload);
        if (required_arena > s.arena.size || s.raw_vertices.size() > s.raw_buffer.size)
            recyclable.clear();
        reserve_arena(required_arena);
        reserve_raw_buffer();
        begin_commands();
        const auto textures_started = s.timing_diagnostic ? Clock::now() : Clock::time_point{};
        for (const auto key : s.pending_texture_keys) {
            ++s.report.pending_texture_entries_checked;
            const auto it = s.textures.find(key);
            if (it == s.textures.end()) continue; // Evicted before its upload.
            auto &t = it->second;
            t.pending_queued = false;
            if (!t.pending.empty()) {
                // Allocate a fresh image on content change: another sampler key may
                // still legitimately refer to the previous shared image.
                auto &images = t.replacement ? s.shared_replacements : s.shared_images;
                auto &weak = images[t.share_key];
                auto shared = weak.lock();
                if (shared && !shared->retired &&
                    shared->width == t.width && shared->height == t.height && shared->levels == t.levels) {
                    set_texture_image(t, shared);
                    ++s.report.shared_texture_images;
                } else {
                    shared.reset();
                    const auto resource_started = s.timing_diagnostic ? Clock::now() : Clock::time_point{};
                    auto image = reuse_texture_object(recyclable, t);
                    if (image) {
                        ++s.report.vulkan_texture_object_reuses;
                    } else {
                        image = create_image(t.width, t.height, t.levels,
                                             false, false, false, VK_FORMAT_UNDEFINED, true, &recyclable);
                        if (s.timing_diagnostic) {
                            ++s.report.perf_texture_resource_calls;
                            s.report.perf_texture_resource_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(
                                Clock::now() - resource_started).count();
                        }
                    }
                    set_texture_image(t, std::move(image));
                    upload(*t.image, t.pending);
                    ++s.report.texture_image_uploads;
                    s.report.texture_image_upload_bytes += t.pending.size();
                    weak = t.image;
                }
                t.image->pending_replacement = t.pending_replacement;
                // Even an upload with no draw must survive the submission fence.
                retain_frame_image(t.image);
                clear_pending_texture(t);
                t.pending.shrink_to_fit();
            }
        }
        s.pending_texture_keys.clear();
        recyclable.clear();
        add_time(s.report.perf_vulkan_pending_texture_ns, textures_started);
        // Actual device allocations can exceed the pending pixel byte estimate.
        drain_retired_textures(s, 0u, true);
        if (geometry_bytes > s.arena.size - s.cursor) {
            submit(Submission::UploadFlush);
            ++s.report.upload_batch_flushes;
            begin_commands();
        }
        // Upload/adoption publishes the immutable content signature once.
        // Unchanged draws need neither a texture lookup nor a weak-map rewrite
        // here; their descriptor lookup below already resolves the same image.
        auto vertex_offset = allocate(s.vertices.size() * sizeof(GeGpuVertex));
        if (!s.vertices.empty()) std::memcpy(s.arena.mapped + vertex_offset, s.vertices.data(),
                    s.vertices.size() * sizeof(GeGpuVertex));
        const auto packed_offset = allocate(s.packed_vertices.size());
        if (!s.packed_vertices.empty())
            std::memcpy(s.arena.mapped + packed_offset, s.packed_vertices.data(), s.packed_vertices.size());
        const auto index_offset = allocate(s.indices.size() * sizeof(std::uint32_t));
        if (!s.indices.empty()) {
            std::memcpy(s.arena.mapped + index_offset, s.indices.data(), s.indices.size() * sizeof(std::uint32_t));
            vkCmdBindIndexBuffer(s.command, s.arena.buffer, index_offset, VK_INDEX_TYPE_UINT32);
        }
        const auto model_offset=allocate(s.models.size()*model_stride,s.uniform_alignment);
        for(std::size_t i=0;i<s.models.size();++i)
            std::memcpy(s.arena.mapped+model_offset+i*model_stride,&s.models[i],sizeof(GeGpuModelState));
        s.report.staged_vertices += s.vertices.size() + s.packed_vertices.size() / 10 + s.frame_raw_vertices;
        s.report.staged_bytes += s.vertices.size() * sizeof(GeGpuVertex) +
            s.packed_vertices.size() + s.raw_vertices.size() + s.indices.size() * sizeof(std::uint32_t);
        const TemporalCamera *camera = nullptr;
        for (const auto &candidate : std::span(s.temporal.cameras).first(s.temporal.camera_count)) {
            const bool displayed = candidate.target == s.display;
            if (!camera || (displayed && camera->target != s.display) ||
                (displayed == (camera->target == s.display) && candidate.weight > camera->weight))
                camera = &candidate;
        }
        const Batch *scene_end = camera ? temporal_scene_end(s, camera->target) : nullptr;
        GeTemporalMatrix world_to_clip{}, clip_to_world{};
        auto &dlss = s.dlss;
        bool temporal_render = false;
        if (dlss.active && scene_end) {
            const auto &viewport_target = target_for(camera->target);
            world_to_clip = ge_temporal_world_to_clip(camera->view, camera->projection, camera->viewport,
                camera->depth_viewport, viewport_target.logical_width, viewport_target.logical_height);
            temporal_render = ge_temporal_inverse(world_to_clip, clip_to_world);
        }
        const auto jitter = temporal_render ? ge_temporal_jitter(dlss.frames) : std::array<float, 2>{};
        const auto temporal_source = [&](std::uint32_t address) -> Target * {
            if (!dlss.active) return nullptr;
            auto current = s.targets.find(address);
            const auto usable = [&](const Target &target) {
                return target.epoch == s.epoch || (target.epoch && target.epoch + 1 == s.epoch &&
                    (current == s.targets.end() || current->second->epoch != s.epoch));
            };
            if (auto found = dlss.compositions.find(address); found != dlss.compositions.end() &&
                usable(*found->second)) return found->second.get();
            if (dlss.scene && dlss.scene->address == address && usable(*dlss.scene))
                return dlss.scene.get();
            return nullptr;
        };
        for (const auto &b : s.batches) {
            auto &native = target_for(b.draw.framebuffer_address);
            Target *output = temporal_source(native.address);
            if (output && output->epoch != s.epoch) output = nullptr;
            const bool feedback = is_feedback(b.draw) && !b.draw.clear_mode;
            const auto source_address = b.draw.texture_address & address_mask;
            Target *enhanced_source = feedback ? temporal_source(source_address) : nullptr;
            if (!output && b.draw.through && enhanced_source && native.address != source_address &&
                native.logical_width >= 480 && native.logical_height >= 272 &&
                (dlss.compositions.contains(native.address) || dlss.compositions.size() < 4)) {
                output = &enhanced_target(dlss.compositions[native.address], native);
                if (native.epoch == s.epoch) {
                    blit_target_image(*native.color, *output->color);
                    blit_target_image(*native.depth, *output->depth);
                    output->epoch = s.epoch;
                }
            }
            auto &t = output ? *output : native;
            ensure_target(t);
            std::shared_ptr<Image> texture = s.white;
            bool textured = false;
            if (b.draw.texture_enabled && !b.draw.clear_mode) {
                if (feedback) {
                    auto &source = enhanced_source ? *enhanced_source : target_for(b.draw.texture_address);
                    ensure_target(source);
                    if (&source == &t) {
                        if (!t.snapshot)
                            t.snapshot = create_image(source.color->width, source.color->height);
                        transition(*source.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                        transition(*t.snapshot, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                        VkImageCopy copy{};
                        copy.srcSubresource =
                            copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                        copy.extent = {source.color->width, source.color->height, 1};
                        vkCmdCopyImage(s.command, source.color->image, source.color->layout,
                                       t.snapshot->image, t.snapshot->layout, 1, &copy);
                        texture = t.snapshot;
                    } else
                        texture = source.color;
                    ++s.report.vram_feedback_refreshes;
                    textured = true;
                } else {
                    auto *entry=find_texture(texture_key(b.draw));
                    if (entry && entry->image) {
                        texture = entry->image;
                        textured = true;
                        entry->used_epoch = s.epoch;
                    }
                }
            }
            retain_frame_image(texture);
            transition(*texture, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            begin_target(t);
            auto pipeline = pipeline_for(b);
            auto &bound = s.bound;
            // Count emitted/reused state calls separately from actual draws.
            const auto changed = [&](bool different) {
                const bool emit = !s.cache_commands || different;
                if (emit) ++s.report.command_state_emitted; else ++s.report.command_state_reused;
                return emit;
            };
            if (changed(bound.pipeline != pipeline)) {
                vkCmdBindPipeline(s.command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
                bound.pipeline = pipeline;
            }
            const auto target_width = t.color->width, target_height = t.color->height;
            VkViewport viewport{0, 0, float(target_width), float(target_height), 0, 1};
            if (changed(!bound.have_viewport || std::memcmp(&bound.viewport, &viewport, sizeof(viewport)) != 0)) {
                vkCmdSetViewport(s.command, 0, 1, &viewport);
                bound.viewport = viewport;
                bound.have_viewport = true;
            }
            auto scale = [](int v, std::uint32_t logical, std::uint32_t physical) {
                return std::int32_t(std::clamp<std::int64_t>(
                    static_cast<std::int64_t>(std::ceil(double(v) * physical / std::max(1u, logical) - 0.5)), 0, physical));
            };
            auto x0 = scale(b.draw.scissor_x0, t.logical_width, target_width),
                 x1 = scale(b.draw.scissor_x1 + 1, t.logical_width, target_width);
            auto y0 = scale(b.draw.scissor_y0, t.logical_height, target_height),
                 y1 = scale(b.draw.scissor_y1 + 1, t.logical_height, target_height);
            if (x1 <= x0 || y1 <= y0)
                continue;
            VkRect2D scissor{{x0, y0}, {std::uint32_t(x1 - x0), std::uint32_t(y1 - y0)}};
            if (changed(!bound.have_scissor || std::memcmp(&bound.scissor, &scissor, sizeof(scissor)) != 0)) {
                vkCmdSetScissor(s.command, 0, 1, &scissor);
                bound.scissor = scissor;
                bound.have_scissor = true;
            }
            auto fix = b.draw.blend_fix_source;
            float constants[] = {float(fix & 255) / 255, float((fix >> 8) & 255) / 255,
                                 float((fix >> 16) & 255) / 255, 1};
            if (changed(!bound.have_blend || std::memcmp(bound.blend.data(), constants, sizeof(constants)) != 0)) {
                vkCmdSetBlendConstants(s.command, constants);
                std::copy_n(constants, 4, bound.blend.begin());
                bound.have_blend = true;
            }
            auto u = uniforms(b, t, textured);
            if (temporal_render && !output && !b.draw.through && !b.draw.clear_mode &&
                native.address == camera->target) {
                u.format[1] = std::bit_cast<std::uint32_t>(2.0f * jitter[0] / target_width);
                u.format[2] = std::bit_cast<std::uint32_t>(2.0f * jitter[1] / target_height);
            }
            const bool uniform_changed = !s.cache_commands || !bound.have_uniform ||
                std::memcmp(&bound.uniform, &u, sizeof(u)) != 0;
            if (uniform_changed) {
                const auto offset = allocate(sizeof(u), s.uniform_alignment);
                std::memcpy(s.arena.mapped + offset, &u, sizeof(u));
                bound.uniform = u;
                bound.uniform_offset = static_cast<std::uint32_t>(offset);
                bound.have_uniform = true;
                ++s.report.uniform_uploads;
            }
            std::array<VkDescriptorSet, 2> sets{
                descriptor(*texture, sampler_for(b.draw, is_feedback(b.draw), texture->levels)), s.uniform_set};
            const bool texture_changed = !s.cache_commands || bound.texture != sets[0];
            if (changed(texture_changed || uniform_changed)) {
                // Bind both in one call when both changed; otherwise preserve
                // the unchanged set, including its dynamic uniform offset.
                const unsigned first = texture_changed ? 0 : 1;
                const unsigned count = texture_changed && uniform_changed ? 2 : 1;
                vkCmdBindDescriptorSets(s.command, VK_PIPELINE_BIND_POINT_GRAPHICS, s.pipeline_layout,
                    first, count, sets.data() + first, uniform_changed ? 1 : 0,
                    uniform_changed ? &bound.uniform_offset : nullptr);
                bound.texture = sets[0];
            }
            if(b.raw) {
                const auto offset=static_cast<std::uint32_t>(model_offset+b.model_index*model_stride);
                vkCmdBindDescriptorSets(s.command,VK_PIPELINE_BIND_POINT_GRAPHICS,s.pipeline_layout,
                    2,1,&s.model_set,1,&offset);
            }
            const auto offset_in_buffer = b.packed ? packed_offset : vertex_offset;
            if (!b.raw && changed(!bound.have_vertex || bound.vertex_offset != offset_in_buffer)) {
                vkCmdBindVertexBuffers(s.command, 0, 1, &s.arena.buffer, &offset_in_buffer);
                bound.vertex_offset = offset_in_buffer;
                bound.have_vertex = true;
            }
            // A fan with fewer than three vertices has no index stream.
            // Do not issue an indexed draw without a bound index buffer.
            if (b.count) {
                if (b.indexed)
                    vkCmdDrawIndexed(s.command, b.count, 1, b.first_index, std::int32_t(b.first), 0);
                else
                    vkCmdDraw(s.command, b.count, 1, b.first, 0);
            }
            if (b.draw.texture_enabled && !textured)
                ++s.report.missing_texture_draw_calls;
            if (blend_variant(b.draw) == 5)
                ++s.report.unsupported_blend_game_draw_calls;
            if (textured)
                ++s.report.textured_game_draw_calls;
            if (&b == scene_end) {
                if (s.temporal.enabled) capture_temporal_scene(t, *camera, vblank);
                if (temporal_render)
                    (void)reconstruct_temporal_scene(t, world_to_clip, clip_to_world, jitter, *camera, vblank);
            }
        }
        end_pass();
        report_cache_memory();
        auto found = s.targets.find(s.display);
        const auto *high = temporal_source(s.display);
        if (!high && (dlss.frames == 1 || dlss.frames == 120) && scene_end && std::getenv("VCS_DLSS_TRACE")) {
            std::cerr << "[DLSS route] scene=" << camera->target << " display=" << s.display << '\n';
            for (const auto &observed : std::span(s.temporal.cameras).first(s.temporal.camera_count))
                std::cerr << "[DLSS route] camera target=" << observed.target << " weight=" << observed.weight << '\n';
            std::uint32_t previous_source = UINT32_MAX, previous_target = UINT32_MAX;
            for (const auto &b : s.batches) {
                if (!is_feedback(b.draw)) continue;
                const auto source = b.draw.texture_address & address_mask;
                const auto destination = b.draw.framebuffer_address & address_mask;
                if (source == previous_source && destination == previous_target) continue;
                previous_source = source;
                previous_target = destination;
                std::cerr << "[DLSS route] " << source << " -> " << destination << " through=" << b.draw.through << '\n';
            }
        }
        const bool ready = (high && high->rendered) || (found != s.targets.end() && found->second->rendered &&
            found->second->color->width == s.width && found->second->color->height == s.height &&
            (found->second->epoch == s.epoch || s.owned != s.display));
        if (ready) {
            auto *color = high ? high->color.get() : found->second->color.get();
            if (high && (++dlss.presented == 1 || dlss.presented % 120 == 0))
                std::cerr << (dlss.fsr ? "[FSR] " : "[DLSS] ") << "presented frames="
                          << dlss.presented << " vblank=" << vblank << '\n';
            if (!high && s.fxaa) {
                postprocess(*color, *s.post_aa, PostPass::Fxaa);
                color = s.post_aa.get();
            }
            if (!high && s.fsr) {
                postprocess(*color, *s.post_upscaled, PostPass::Easu);
                postprocess(*s.post_upscaled, *s.post_sharpened, PostPass::Rcas);
                color = s.post_sharpened.get();
            }
            generate_midpoint(s, *color, vblank);
            record_frame_readback(s, *color, s.readback[s.write_readback_slot]);
        }
        const auto assembled = std::chrono::steady_clock::now();
        if (s.async_readback) {
            // Uploaded and sampled images were retained once per image while
            // recording. Unused cache entries need no per-frame ownership work.
            s.pending_frame = ready;
            s.pending_vblank = vblank;
            s.pending_display = s.display;
        }
        submit(Submission::Frame, !s.async_readback, vblank);
        if (!s.async_readback) report_temporal_scene();
        const auto completed = std::chrono::steady_clock::now();
        if (!s.async_readback) report_gpu_execution(s);
        s.assemble_ms += std::chrono::duration<double, std::milli>(assembled-frame_started).count();
        s.wait_ms += std::chrono::duration<double, std::milli>(completed-assembled).count();
        s.vertices.clear();
        s.packed_vertices.clear();
        s.raw_vertices.clear();s.models.clear();s.frame_raw_vertices=0;
        s.indices.clear();
        s.batches.clear();
        s.temporal.camera_count = 0;
        ++s.epoch;
        s.hd_uploads = 0;
        s.hd_bytes = 0;
        if (ready) {
            if (!s.async_readback) {
                publish_frame_readback(s);
                complete_midpoint(s, vblank);
                s.readback_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now()-completed).count();
                s.owned = s.display;
                s.report.presented_framebuffer_target = s.display;
                s.report.game_frame_vblank = vblank;
            }
            ++s.report.game_frames;
            if (s.report.game_frames == 1)
                s.perf_started = std::chrono::steady_clock::now();
            if (s.report.game_frames % 120 == 0 && std::getenv("PSPRECOMP_VULKAN_STATS")) {
                auto now = std::chrono::steady_clock::now();
                auto seconds = std::chrono::duration<double>(now - s.perf_started).count();
                std::cerr << "[Vulkan perf] frames=" << s.report.game_frames
                          << " fps=" << 120 / seconds << " draws=" << s.report.game_draw_calls
                          << " hw=" << s.report.hw_transform_draw_calls
                          << " geometry_bytes=" << s.report.staged_bytes
                          << " raw_draws=" << s.report.raw_model_draw_calls
                          << " raw_vertices=" << s.report.raw_model_vertices
                          << " packed_draws=" << s.packed_draws
                          << " packed_vertex_bytes=" << s.packed_vertex_bytes
                          << " feedback=" << s.report.vram_feedback_refreshes
                          << " textures=" << s.textures.size()
                          << " texture_bytes=" << s.report.resident_texture_bytes
                          << " target_bytes=" << s.report.resident_target_bytes
                          << " targets=" << s.targets.size()
                          << " upload_flushes=" << s.report.upload_batch_flushes
                          << " unsupported_blend=" << s.report.unsupported_blend_game_draw_calls
                          << " state_emitted=" << s.report.command_state_emitted << " state_reused=" << s.report.command_state_reused
                          << " uniform_writes=" << s.report.uniform_uploads
                          << " eviction_scans=" << s.report.texture_eviction_entries_scanned
                          << " evicted_textures=" << s.report.evicted_textures
                          << " pending_checks=" << s.report.pending_texture_entries_checked
                          << " retained_images=" << s.report.inflight_image_references
                          << " assemble_ms=" << s.assemble_ms/120 << " wait_ms=" << s.wait_ms/120
                          << " readback_ms=" << s.readback_ms/120
                          << '\n';
                s.assemble_ms = s.wait_ms = s.readback_ms = 0;
                s.perf_started = now;
            }
        }
        return s.async_readback ? previous_ready : ready;
    } catch (const std::exception &e) {
        fail("frame", e);
        s.vertices.clear();
        s.packed_vertices.clear();
        s.raw_vertices.clear();s.models.clear();s.frame_raw_vertices=0;
        s.indices.clear();
        s.batches.clear();
        s.enabled = false;
        s.report.active = GeGpuBackendKind::Software;
        return false;
    }
}
bool ge_gpu_backend_copy_game_frame_rgba(std::span<std::byte> out) noexcept {
    const auto v = ge_gpu_backend_game_frame_rgba();
    if (out.size() < v.size() || v.empty())
        return false;
    std::copy(v.begin(), v.end(), out.begin());
    return true;
}
std::span<const std::byte> ge_gpu_backend_game_frame_rgba() noexcept {
    const auto &s = state();
    if (s.published_readback_slot) {
        const auto &ready = s.readback[*s.published_readback_slot];
        return {ready.mapped, static_cast<std::size_t>(ready.size)};
    }
    return s.rgba;
}
std::span<const std::byte> ge_gpu_backend_interpolated_frame_rgba() noexcept {
    auto &fg = state().generation;
    return fg.active ? std::span<const std::byte>(fg.rgba) : std::span<const std::byte>{};
}
bool ge_gpu_backend_reconfigure(std::string &) { return false; }
bool ge_gpu_backend_set_frame_generation(bool enabled, std::string &error) {
    auto &s = state();
    if (enabled == s.generation.active) return true;
    constexpr std::string_view marker = "; Vulkan frame generation 2x";
    try {
        if (enabled) {
            if (!s.enabled || !s.report.frame_generation_available) {
                error = "Geração de quadros indisponível no renderizador ativo.";
                return false;
            }
            try {
                create_frame_generation(s);
            } catch (...) {
                destroy_frame_generation(s);
                throw;
            }
            s.report.message += marker;
        } else {
            // Frame readback may still be pending. Preserve the real image and
            // its fence, while dropping the generated image and its history.
            if (s.pending_submission)
                check(vkWaitForFences(s.device, 1, &s.fence, VK_TRUE, 10'000'000'000ull),
                      "frame generation fence");
            destroy_frame_generation(s);
            if (s.report.message.ends_with(marker))
                s.report.message.resize(s.report.message.size() - marker.size());
        }
        std::cerr << "[frame-generation] active=" << enabled << " produced=" << s.report.generated_frames << '\n';
        return true;
    } catch (const std::exception &exception) {
        error = exception.what();
        return false;
    }
}
bool ge_gpu_backend_presents_directly() noexcept { return false; }
std::uint32_t ge_gpu_backend_owned_framebuffer() noexcept { return state().owned; }
std::uint32_t ge_gpu_backend_display_framebuffer() noexcept { return state().display; }
bool ge_gpu_backend_copy_offscreen_rgba(std::span<std::byte>) noexcept { return false; }
void ge_gpu_backend_mark_window_presented() noexcept {
    state().report.gpu_frame_presented_to_window = true;
}
GeGpuBackendReport ge_gpu_backend_report() { return state().report; }
const char *ge_gpu_backend_name(GeGpuBackendKind kind) noexcept {
    switch (kind) {
    case GeGpuBackendKind::Vulkan:
        return "Vulkan";
    case GeGpuBackendKind::DirectX12:
        return "DirectX 12";
    default:
        return "software";
    }
}
} // namespace vcs
