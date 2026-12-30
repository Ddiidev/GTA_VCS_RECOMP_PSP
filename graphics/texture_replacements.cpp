#include "texture_replacements.hpp"
#include "vcs_config.hpp"
#include "graphics_settings.hpp"
#define XXH_INLINE_ALL
#include "../third_party/xxhash/xxhash.h"
#if defined(PSPRECOMP_PNG_TEXTURES)
#include <png.h>
#endif
#if defined(_WIN32)
#include <windows.h>
#include <wincodec.h>
#endif

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <unordered_map>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_set>

namespace vcs {
namespace {
std::uint32_t word(const std::uint8_t *p) noexcept {
    return p[0] | std::uint32_t(p[1]) << 8 | std::uint32_t(p[2]) << 16 | std::uint32_t(p[3]) << 24;
}
std::string trim(std::string s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    return first == s.npos ? "" : s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
}
struct Key {
    std::uint32_t address{}, palette{}, data{};
    auto operator<=>(const Key &) const = default;
};
struct Picture {
    std::uint64_t last_used{};
    std::uint32_t width{}, height{}, levels{};
    std::vector<std::byte> pixels;
};
struct Pack {
    ~Pack();
    bool initialized{}, enabled{};
    std::filesystem::path directory;
    std::map<Key, std::string> entries;
    std::unordered_map<std::uint64_t, const std::string *> filenames;
    std::unordered_map<std::uint64_t, std::shared_ptr<Picture>> pictures;
    std::uint64_t hits{}, misses{};
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::string> pending;
    std::vector<const std::string *> warmup;
    std::size_t decoded_limit{};
    std::uint64_t warm_loads{}, deferred_requests{};
    std::unordered_set<std::string> pending_names;
    std::thread worker;
    bool stopping{};
    bool async{};
    std::size_t resident_bytes{};
    std::unordered_set<std::string> failed;
    std::uint64_t use_tick{};
    std::uint64_t worker_loads{}, worker_evictions{};
};
constexpr std::size_t kMaxDecodedBytes = 256u * 1024u * 1024u;
constexpr std::size_t kLargeDecodedBytes = 1536u * 1024u * 1024u;
constexpr std::size_t kMaxPendingPictures = 256u;
constexpr std::size_t kVehicleWarmupPictures = 16u;
Pack &pack() { static Pack p; return p; }
std::uint64_t picture_id(const std::string &name) noexcept {
    const auto id = XXH64(name.data(), name.size(), 0x564353544558ULL);
    return id == 0u ? 1u : id;
}
#if defined(_WIN32)
struct WicFactory {
    IWICImagingFactory *instance{};
    bool uninitialize{};

    WicFactory() {
        const auto apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        uninitialize = SUCCEEDED(apartment);
        if (uninitialize || apartment == RPC_E_CHANGED_MODE)
            CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                             IID_PPV_ARGS(&instance));
    }
    ~WicFactory() {
        if (instance) instance->Release();
        if (uninitialize) CoUninitialize();
    }
};
#endif

void initialize() {
    auto &p = pack();
    if (p.initialized) return;
    p.initialized = true;
    const auto &config = vcs_configuration();
    if (!config.texture_replacements) return;
    p.directory = config.texture_directory;
    if (p.directory.is_relative())
        p.directory = std::filesystem::weakly_canonical(config.source_path).parent_path() / p.directory;
    std::ifstream input(p.directory / "textures.ini");
    if (!input) {
        std::fprintf(stderr, "[HD textures] missing textures.ini: %s\n", p.directory.string().c_str());
        return;
    }
    std::string line, section, hash = "quick";
    bool unsupported = false;
    while (std::getline(input, line)) {
        line = trim(line.substr(0, line.find_first_of("#;")));
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']') { section = line.substr(1, line.size()-2); continue; }
        const auto equal = line.find('=');
        if (equal == line.npos) continue;
        const auto left = trim(line.substr(0, equal)), right = trim(line.substr(equal+1));
        if (section == "options" && left == "hash") hash = right;
        if (section == "hashranges" || (section == "options" && left == "reduceHash" && right != "false")) unsupported = true;
        if (section != "hashes" || left.size() != 24) continue;
        if (left.find_first_not_of("0123456789abcdefABCDEF") != left.npos) continue;
        const std::filesystem::path file(right);
        if (file.is_absolute()) continue;
        bool parent = false;
        for (const auto &part : file) parent |= part == "..";
        if (parent) continue;
        Key key{static_cast<std::uint32_t>(std::stoul(left.substr(0,8), nullptr, 16)),
                static_cast<std::uint32_t>(std::stoul(left.substr(8,8), nullptr, 16)),
                static_cast<std::uint32_t>(std::stoul(left.substr(16,8), nullptr, 16))};
        p.entries[key] = right;
    }
    p.enabled = hash == "quick" && !unsupported && !p.entries.empty();
    if (p.enabled)
        for (const auto &entry : p.entries)
            p.filenames.emplace(picture_id(entry.second), &entry.second);
    std::fprintf(stderr, "[HD textures] %s entries=%zu directory=%s\n",
        p.enabled ? "enabled" : "unsupported pack settings", p.entries.size(), p.directory.string().c_str());
}

std::shared_ptr<Picture> decode_picture(const std::string &name, bool log) {
    auto &p = pack();
    std::shared_ptr<Picture> result;
#if defined(PSPRECOMP_PNG_TEXTURES)
    png_image png{}; png.version = PNG_IMAGE_VERSION;
    const auto file = p.directory / name;
    if (!png_image_begin_read_from_file(&png, file.string().c_str())) return {};
    if (!png.width || !png.height || png.width > 4096 || png.height > 4096) {
        png_image_free(&png); return {};
    }
    png.format = PNG_FORMAT_RGBA;
    auto image = std::make_shared<Picture>();
    image->width = png.width; image->height = png.height;
    image->levels = 1;
    image->pixels.resize(PNG_IMAGE_SIZE(png));
    if (!png_image_finish_read(&png, nullptr, image->pixels.data(), 0, nullptr)) {
        png_image_free(&png); return {};
    }
    png_image_free(&png);
    // Build replacement mip levels from the HD image, never mix in PSP mips.
    generate_graphics_mipmaps(image->pixels, image->width, image->height, image->levels);
    result = image;
#elif defined(_WIN32)
    const auto file = p.directory / name;
    // Reuse COM and the codec factory across a burst of sector textures.
    thread_local WicFactory factory;
    if (!factory.instance) return {};
    IWICBitmapDecoder *decoder = nullptr;
    IWICBitmapFrameDecode *frame = nullptr;
    IWICFormatConverter *converter = nullptr;
    struct WicGuard {
        IWICBitmapDecoder *&decoder;
        IWICBitmapFrameDecode *&frame;
        IWICFormatConverter *&converter;
        ~WicGuard() {
            if (converter) converter->Release();
            if (frame) frame->Release();
            if (decoder) decoder->Release();
        }
    };
    WicGuard guard{decoder, frame, converter};
    if (FAILED(factory.instance->CreateDecoderFromFilename(file.c_str(), nullptr, GENERIC_READ,
                                                           WICDecodeMetadataCacheOnDemand, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) ||
        FAILED(factory.instance->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame, GUID_WICPixelFormat32bppRGBA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeCustom))) {
        return {};
    }
    UINT width = 0, height = 0;
    if (FAILED(converter->GetSize(&width, &height)) || width == 0 || height == 0 ||
        width > 4096 || height > 4096) {
        return {};
    }
    auto image = std::make_shared<Picture>();
    image->width = width;
    image->height = height;
    image->levels = 1;
    image->pixels.resize(static_cast<std::size_t>(width) * height * 4u);
    if (FAILED(converter->CopyPixels(nullptr, width * 4u, static_cast<UINT>(image->pixels.size()),
                                     reinterpret_cast<BYTE *>(image->pixels.data())))) {
        return {};
    }
    generate_graphics_mipmaps(image->pixels, image->width, image->height, image->levels);
    result = image;
#endif
    if (result && log)
        std::fprintf(stderr, "[HD textures] loaded %s %ux%u mips=%u\n",
                     name.c_str(), result->width, result->height, result->levels);
    return result;
}

void decode_worker() {
    auto &p = pack();
    for (;;) {
        std::string name;
        bool speculative = false;
        {
            std::unique_lock lock(p.mutex);
            p.wake.wait(lock, [&] { return p.stopping || !p.pending.empty() || !p.warmup.empty(); });
            if (p.stopping) { p.pending.clear(); p.pending_names.clear(); return; }
            if (!p.pending.empty()) {
                name = std::move(p.pending.front());
                p.pending.pop_front();
            } else {
                // Serve visible textures first. Speculation never fills the
                // demand queue or evicts a texture already in use.
                const auto &candidate = *p.warmup.back();
                p.warmup.pop_back();
                if (p.pictures.contains(picture_id(candidate)) || p.failed.contains(candidate)) continue;
                try {
                    name = candidate;
                    if (!p.pending_names.insert(name).second) continue;
                } catch (...) { continue; }
                speculative = true;
            }
        }
        std::shared_ptr<Picture> image;
        try { image = decode_picture(name, false); } catch (...) {}
        std::lock_guard lock(p.mutex);
        p.pending_names.erase(name);
        if (p.stopping) return;
        try {
            if (!image) {
                if (!speculative) p.failed.insert(name);
                continue;
            }
            const auto bytes = image->pixels.size();
            if (speculative && p.resident_bytes + bytes > p.decoded_limit / 2) {
                p.warmup.clear();
                continue;
            }
            while (p.resident_bytes + bytes > p.decoded_limit) {
                auto victim = p.pictures.end();
                for (auto it = p.pictures.begin(); it != p.pictures.end(); ++it) {
                    if (it->second.use_count() != 1) continue;
                    if (victim == p.pictures.end() || it->second->last_used < victim->second->last_used)
                        victim = it;
                }
                if (victim == p.pictures.end()) break;
                p.resident_bytes -= victim->second->pixels.size();
                p.pictures.erase(victim);
                ++p.worker_evictions;
            }
            if (p.resident_bytes + bytes <= p.decoded_limit) {
                image->last_used = ++p.use_tick;
                p.pictures.emplace(picture_id(name), std::move(image));
                p.resident_bytes += bytes;
                ++p.worker_loads;
                if (speculative) ++p.warm_loads;
            }
        } catch (...) {}
    }
}

Pack::~Pack() {
    {
        std::lock_guard lock(mutex);
        stopping = true;
        wake.notify_all();
    }
    if (worker.joinable()) worker.join();
}

void enqueue_picture(Pack &p, const std::string &name) {
    if (p.pending.size() >= kMaxPendingPictures) return;
    const auto [entry, inserted] = p.pending_names.insert(name);
    if (!inserted) return;
    try { p.pending.push_back(name); }
    catch (...) { p.pending_names.erase(entry); throw; }
    p.wake.notify_one();
}

TextureReplacement load_picture(const std::string &name, std::uint64_t id) {
    auto &p = pack();
    const auto ready = [id](const std::shared_ptr<Picture> &image) {
        return TextureReplacement{id, image->width, image->height, image->levels, image->pixels, image};
    };
    {
        std::lock_guard lock(p.mutex);
        if (auto it = p.pictures.find(id); it != p.pictures.end()) {
            it->second->last_used = ++p.use_tick;
            return ready(it->second);
        }
        if (p.failed.contains(name)) return {};
        if (p.async) {
            ++p.deferred_requests;
            try { enqueue_picture(p, name); } catch (...) { return {}; }
            return {id, 0, 0, 0, {}, {}, true};
        }
    }
    std::shared_ptr<Picture> image;
    try { image = decode_picture(name, true); } catch (...) {}
    std::lock_guard lock(p.mutex);
    if (image) {
        image->last_used = ++p.use_tick;
        p.pictures.emplace(id, image);
        p.resident_bytes += image->pixels.size();
        return ready(image);
    }
    p.failed.insert(name);
    return {};
}
} // namespace

std::uint32_t replacement_quick_hash(std::span<const std::uint8_t> bytes,
                                    std::uint32_t guest_address) noexcept {
    // Scalar implementation of the PPSSPP quick texture hash format, using
    // explicit little-endian lanes and defined unsigned modular arithmetic.
    if ((guest_address & 15) || (bytes.size() & 63)) {
        std::uint32_t sum = 0;
        for (std::size_t i=0; i+8<=bytes.size(); i+=8) sum = (sum + word(bytes.data()+i)) ^ word(bytes.data()+i+4);
        return sum;
    }
    std::array<std::uint32_t,4> lanes{};
    std::array<std::uint32_t,4> factors{0x9bd9c00bu, 0xb6514b73u, 0x43094d9bu, 0x00010083u};
    const auto multiply_halves = [](std::uint32_t a, std::uint32_t b) {
        return ((a*b)&0xffffu) | (((a>>16)*(b>>16))<<16);
    };
    const auto add_halves = [](std::uint32_t a, std::uint32_t b) {
        return ((a+b)&0xffffu) | ((((a>>16)+(b>>16))&0xffffu)<<16);
    };
    for (std::size_t block=0; block<bytes.size(); block+=64) for (unsigned lane=0; lane<4; ++lane) {
        const auto *base = bytes.data()+block+lane*4;
        auto value = add_halves(lanes[lane], multiply_halves(word(base), factors[lane]));
        value = (value ^ word(base+16)) + word(base+32);
        lanes[lane] = value ^ multiply_halves(word(base+48), factors[lane]);
        factors[lane] = add_halves(factors[lane], 0x24552455u);
    }
    std::uint32_t sum=0;
    for (unsigned i=0; i<4; ++i) sum += lanes[i] + factors[i];
    return sum;
}

TextureReplacement find_texture_replacement(const psprecomp::GuestMemory &memory,
    const std::array<std::uint32_t, 256> &commands, const GeGpuDrawDescriptor &d) {
    if (!vcs_configuration().texture_replacements) return {};
    auto &p=pack();
    if (!p.initialized) {
        initialize();
#if defined(_WIN32)
        // Vulkan also needs the decoder on first use after HD is enabled
        // from the menu. DX12 starts its worker during backend startup.
        if (p.enabled && vcs_configuration().rendering.backend == RenderingBackend::Vulkan) {
            const char *setting = std::getenv("PSPRECOMP_VULKAN_ASYNC_HD");
            if (!setting || std::strcmp(setting, "0") != 0)
                configure_texture_replacement_async(true);
        }
#endif
    }
    if (!p.enabled || d.texture_format > 10 || !d.texture_buffer_width ||
        !d.texture_width || !d.texture_height) return {};
    constexpr unsigned bits[]{16,16,16,32,4,8,16,32,4,8,8};
    const auto bpp=bits[d.texture_format], stride=d.texture_buffer_width*bpp/8, row=d.texture_width*bpp/8;
    const std::uint64_t size = d.texture_buffer_width <= d.texture_width
        ? (std::uint64_t(d.texture_buffer_width)*d.texture_height + d.texture_width-d.texture_buffer_width)*bpp/8
        : std::uint64_t(d.texture_height-1)*stride+row;
    if (size > 8*1024*1024) return {};
    const auto *raw=memory.raw_pointer(d.texture_address, size);
    if (!raw) return {};
    std::uint32_t data=0;
    if (d.texture_buffer_width <= d.texture_width) data=replacement_quick_hash({raw,static_cast<std::size_t>(size)},d.texture_address);
    else for (unsigned y=0;y<d.texture_height;++y)
        data=(data*11)^replacement_quick_hash({raw+std::size_t(y)*stride,row},d.texture_address+y*stride);
    std::uint32_t palette=commands[0xB8]&0x0f0fu;
    if (d.texture_format >= 4 && d.texture_format <= 7) {
        const auto loaded=(commands[0xC4]&0x3fu)*32u;
        const auto bytes=std::min(1024u,loaded+d.clut_start*(d.clut_format==3?4u:2u));
        const auto *clut=memory.raw_pointer(d.clut_address,bytes);
        if (!clut || !bytes) return {};
        palette ^= XXH32(clut,bytes,0xC0108888u) ^ commands[0xC5];
    }
    // Prefer the most specific key. Zero fields in textures.ini are wildcards.
    const std::string *file=nullptr;
    for (auto address : {d.texture_address&0x3fffffffu,0u}) {
        for (auto pal : {palette,0u}) {
            for (auto hash : {data,0u}) {
                if (auto it=p.entries.find({address,pal,hash});it!=p.entries.end()) { file=&it->second; break; }
            }
            if (file) break;
        }
        if (file) break;
    }
    if (!file || file->empty()) { ++p.misses; return {}; }
    auto result = load_picture(*file, picture_id(*file));
    if (result) ++p.hits;
    return result;
}

TextureReplacement find_texture_replacement(std::uint64_t id) {
    auto &p = pack();
    if (!vcs_configuration().texture_replacements || !p.enabled) return {};
    const auto name = p.filenames.find(id);
    if (name == p.filenames.end()) return {};
    auto result = load_picture(*name->second, id);
    if (result) ++p.hits;
    return result;
}

void reset_texture_replacements() {
    auto &p=pack();
    {
        std::lock_guard lock(p.mutex);
        p.stopping = true;
        p.wake.notify_all();
    }
    if (p.worker.joinable()) p.worker.join();
    if (p.initialized) std::fprintf(stderr,"[HD textures] hits=%llu misses=%llu resident_files=%zu resident_bytes=%zu worker_loads=%llu worker_evictions=%llu warm_loads=%llu deferred_requests=%llu\n",
        static_cast<unsigned long long>(p.hits), static_cast<unsigned long long>(p.misses),
        p.pictures.size(), p.resident_bytes, static_cast<unsigned long long>(p.worker_loads),
        static_cast<unsigned long long>(p.worker_evictions), static_cast<unsigned long long>(p.warm_loads),
        static_cast<unsigned long long>(p.deferred_requests));
    std::lock_guard lock(p.mutex);
    p.initialized = false;
    p.warmup.clear();
    p.warm_loads = p.deferred_requests = 0;
    p.enabled = false;
    p.filenames.clear(); p.entries.clear(); p.pictures.clear(); p.pending.clear(); p.pending_names.clear(); p.failed.clear();
    p.hits = p.misses = p.worker_loads = p.worker_evictions = p.use_tick = 0;
    p.resident_bytes = 0; p.stopping = false; p.async = false; p.directory.clear();
}

void configure_texture_replacement_async(bool enabled, bool preload_world) {
    auto &p = pack();
    if (!enabled) {
        {
            std::lock_guard lock(p.mutex);
            p.stopping = true;
            p.async = false;
            p.warmup.clear();
            p.pending.clear();
            p.pending_names.clear();
            p.wake.notify_one();
        }
        if (p.worker.joinable()) p.worker.join();
        p.stopping = false;
        return;
    }
    if (!vcs_configuration().texture_replacements) return;
    initialize();
    std::lock_guard lock(p.mutex);
    if (!p.worker.joinable()) {
        try { p.worker = std::thread(decode_worker); }
        catch (...) { p.async = false; return; }
    }
    p.async = true;
    p.decoded_limit = preload_world ? kLargeDecodedBytes : kMaxDecodedBytes;
    p.warmup.clear();
    if (preload_world) {
        // filenames has one stable entry per image even when many hashes
        // refer to the same PNG. Large menu images stay demand-driven.
        try {
            for (const auto &[id, path] : p.filenames) {
                if ((path->starts_with("Assets/World/") || path->starts_with("Assets/Characters/")) &&
                    !p.pictures.contains(id))
                    p.warmup.push_back(path);
            }
        } catch (...) { p.warmup.clear(); }
        p.wake.notify_one();
    }
    // This optional pack category is small enough to warm before vehicles appear.
    for (const auto &[key, name] : p.entries) {
        if (p.pending.size() >= kVehicleWarmupPictures) break;
        if (!name.starts_with("Assets/Vehicles/") || p.pictures.contains(picture_id(name)) || p.failed.contains(name))
            continue;
        try { enqueue_picture(p, name); } catch (...) { break; }
    }
}

std::size_t resident_texture_replacements() noexcept {
    auto &p = pack();
    std::lock_guard lock(p.mutex);
    return p.pictures.size();
}

bool texture_replacement_async() noexcept {
    auto &p = pack();
    std::lock_guard lock(p.mutex);
    return p.async;
}
} // namespace vcs
