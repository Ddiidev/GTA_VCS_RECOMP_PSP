#include "texture_replacements.hpp"
#include "vcs_config.hpp"
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <thread>

static void require(bool value, const char *message) {
    if (!value) throw std::runtime_error(message);
}

// 32 × 32 opaque red RGBA PNG, independent of the decoder under test.
static constexpr std::uint8_t red_png[]{
    0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x20,
    0x08, 0x06, 0x00, 0x00, 0x00, 0x73, 0x7a, 0x7a, 0xf4, 0x00, 0x00, 0x00,
    0x2b, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0xed, 0xce, 0x21, 0x01, 0x00,
    0x00, 0x0c, 0x04, 0xa1, 0xeb, 0x5f, 0x7a, 0x8b, 0xf1, 0x06, 0x81, 0xa7,
    0xab, 0x5b, 0x4a, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40,
    0x40, 0x40, 0x40, 0x40, 0x40, 0x60, 0x1d, 0x78, 0x54, 0x0d, 0xf8, 0x6a,
    0x44, 0x50, 0xdd, 0xde, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44,
    0xae, 0x42, 0x60, 0x82};

int main() {
    using namespace vcs;
    const auto root = std::filesystem::temp_directory_path() / "vcs_texture_replacement_tests";
    try {
        std::array<std::uint8_t, 2048> raw{};
        for (unsigned i=0;i<raw.size();++i) raw[i]=static_cast<std::uint8_t>(i*37+11);
        // Golden vectors from the independent PPSSPP scalar reference, not
        // values calculated by the implementation under test.
        for (auto [length,expected] : std::array<std::pair<unsigned,std::uint32_t>,6>{{
            {0,0x9535599c},{8,0x74bcf494},{16,0x212ba000},
            {64,0x9543e480},{128,0x6d186a8c},{1024,0x2b28cbbc}}})
            require(replacement_quick_hash(std::span(raw).first(length))==expected, "PPSSPP quick hash mismatch");
        require(replacement_quick_hash(std::span(raw).subspan(1,64),1)==0x3d013bc0,"unaligned hash mismatch");
        std::filesystem::create_directories(root);
        {
            std::ofstream png(root / "red.png", std::ios::binary);
            png.write(reinterpret_cast<const char *>(red_png), sizeof(red_png));
            require(static_cast<bool>(png), "fixture PNG write failed");
        }
        {std::ofstream out(root/"textures.ini");out << "[options]\nhash=quick\n[hashes]\n00000000000004042b28cbbc = red.png\n";}
        {std::ofstream out(root/"VCSNative.ini");out << "[Textures]\nEnabled=true\nDirectory=.\n";}
#ifdef _WIN32
        _putenv_s("PSPRECOMP_CONFIG", (root / "VCSNative.ini").string().c_str());
#else
        setenv("PSPRECOMP_CONFIG", (root / "VCSNative.ini").string().c_str(), 1);
#endif
        initialize_vcs_configuration(root);
        reset_texture_replacements();
        psprecomp::GuestMemory memory;
        constexpr std::uint32_t address=0x08810000;
        for (unsigned i=0;i<1024;++i) memory.store8(address+i,raw[i]);
        GeGpuDrawDescriptor draw{};draw.texture_address=address;
        draw.texture_width=draw.texture_height=draw.texture_buffer_width=16;
        draw.texture_format=3;
        std::array<std::uint32_t,256> commands{};commands[0xB8]=0xB8000404;
        const auto replacement = find_texture_replacement(memory, commands, draw);
        require(bool(replacement), "mapped PNG was not loaded");
        require(replacement.width==32 && replacement.height==32 && replacement.levels==6,
                "replacement dimensions/mip chain incorrect");
        const auto pixels = replacement.pixels;
        require(pixels[0]==std::byte{255} && pixels[1]==std::byte{0} && pixels.back()==std::byte{255},
                "replacement mip pixels incorrect");
        require(draw.texture_width==16,"guest texture dimensions were modified");
        auto alias = draw;
        alias.texture_address += 0x1000;
        for (unsigned i=0;i<1024;++i) memory.store8(alias.texture_address+i,raw[i]);
        const auto cached = find_texture_replacement(memory, commands, alias);
        require(cached.id == replacement.id && cached.pixels.data() == pixels.data(),
                "same replacement should share the decoded image across guest addresses");
        memory.store8(address,0);
        require(!find_texture_replacement(memory, commands, draw), "changed guest texture reused stale replacement");
        reset_texture_replacements();
        configure_texture_replacement_async(true);
        auto background = find_texture_replacement(memory, commands, alias);
        require(background.loading() && !background, "the initial request must leave the PSP texture available");
        const auto request = background.id;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (background.loading() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            background = find_texture_replacement(request);
        }
        require(background && background.id == cached.id, "background decode did not publish the same replacement");
        reset_texture_replacements();
        require(background.pixels.front() == std::byte{255}, "reset freed pixels still held by the caller");
        std::filesystem::create_directories(root / "Assets/World");
        std::filesystem::copy_file(root / "red.png", root / "Assets/World/test.png",
                                   std::filesystem::copy_options::overwrite_existing);
        {
            std::ofstream out(root / "textures.ini");
            out << "[options]\nhash=quick\n[hashes]\n"
                   "00000000000004042b28cbbc = Assets/World/test.png\n"
                   "00000000000004042b28cbbd = Assets/World/test.png\n"
                   "00000000000004042b28cbbe = red.png\n";
        }
        configure_texture_replacement_async(true, true);
        const auto warm_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!resident_texture_replacements() && std::chrono::steady_clock::now() < warm_deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        require(resident_texture_replacements() == 1, "world warmup must load a unique image before first draw");
        const auto warm = find_texture_replacement(memory, commands, alias);
        require(warm && warm.levels == 6 && warm.pixels.back() == std::byte{255}, "first draw missed warm PNG");
        reset_texture_replacements();
        require(!resident_texture_replacements() && warm.pixels.front() == std::byte{255}, "warm image lifetime");
        std::filesystem::remove_all(root);
        std::puts("Texture hash compatibility, PNG replacement, mip generation and invalidation passed");
        return 0;
    } catch (const std::exception &e) {
        std::fprintf(stderr,"%s\n",e.what());
        std::filesystem::remove_all(root);
        return 1;
    }
}
