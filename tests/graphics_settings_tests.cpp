#include "graphics_settings.hpp"
#include "dx12_frame_generation.hpp"
#include "dx12_texture_reserve.hpp"
#include "graphics_clock.hpp"
#include "ge_gpu_backend.hpp"
#include "ge_temporal_math.hpp"
#include "vcs_camera_input.hpp"
#include "psprecomp/runtime.hpp"
#include <bit>
#include <cmath>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
namespace vcs { void install_draw_distance_patch(psprecomp::Runtime &, const std::filesystem::path &); }
static void require(bool b, const char *m) { if (!b) throw std::runtime_error(m); }
static void dx12_frame_providers() {
    using Provider = vcs::Dx12FrameProvider;
    int calls = 0;
    const auto ready = [&] { ++calls; return true; };
    const auto failed = [&] { ++calls; return false; };
    require(vcs::dx12_frame_provider(false, true, true, ready) == Provider::Off && calls == 0,
            "Native rendering does not initialize frame generation");
    require(vcs::dx12_frame_provider(true, false, true, ready) == Provider::XeSS && calls == 0,
            "Use XeSS without NGX initialization on unsupported adapters");
    require(vcs::dx12_frame_provider(true, true, true, ready) == Provider::Dlss && calls == 1,
            "Prefer DLSS-FG when NGX opens a context");
    require(vcs::dx12_frame_provider(true, true, true, failed) == Provider::XeSS && calls == 2,
            "Fall back to XeSS when discovery succeeds but NGX initialization fails");
    require(vcs::dx12_frame_provider(true, true, false, failed) == Provider::Off && calls == 3,
            "Do not invoke an unavailable XeSS bridge after NGX failure");
    require(vcs::dx12_frame_provider(true, false, false, ready) == Provider::Off && calls == 3,
            "Neither provider is available");
}

static void dx12_reserved_textures() {
    using vcs::dx12_reserve_pages;
    require(dx12_reserve_pages(256, 4096, 192, 2048) == 0 &&
            dx12_reserve_pages(1024, 512, 192, 2048) == 0 &&
            dx12_reserve_pages(512, 4096, 192, 2048) == 16 &&
            dx12_reserve_pages(1024, 2048, 192, 2048) == 32 &&
            dx12_reserve_pages(2048, 8192, 48, 4096) == 12,
            "Reserve honors the heap limit and the texture cache budget");
    require(dx12_reserve_pages(1024, 8192, 192, 0) == 0 &&
            dx12_reserve_pages(1024, 8192, 192, 383) == 0 &&
            dx12_reserve_pages(1024, 8192, 192, 384) == 32 &&
            dx12_reserve_pages(1024, 8192, 192, 2047) == 32 &&
            dx12_reserve_pages(1024, 8192, 191, 2048) == 32 &&
            dx12_reserve_pages(1024, 4096, 192, 2048) == 96,
            "Reserve leaves headroom and needs sufficient local VRAM for the city set");
    constexpr auto count = vcs::dx12_reserve_shapes.size();
    for (std::size_t i = 0; i < count; ++i) {
        const auto shape = vcs::dx12_reserve_shapes[i];
        require(shape.count && shape.city_count >= shape.count &&
                vcs::dx12_reserve_index(shape.side, shape.side, shape.levels) == i,
                "Unique reserve slot for each texture shape");
        require(std::has_single_bit(shape.side) && shape.levels && shape.levels <= std::bit_width(shape.side),
                "Reserved texture has a valid mip chain");
    }
    require(vcs::dx12_reserve_index(128, 128, 1) != vcs::dx12_reserve_index(128, 128, 8),
            "A single mip and a full chain cannot share the same resource");
    require(vcs::dx12_reserve_index(64, 128, 8) == count &&
            vcs::dx12_reserve_index(64, 64, 6) == count &&
            vcs::dx12_reserve_index(1024, 1024, 11) == count,
            "Rectangular, partial and large chains use the on-demand allocator");
}

static void european_draw_distance() {
    psprecomp::Runtime runtime;
    constexpr unsigned far_clip = 0x08A1B100, getter = 0x08A1ED24, resume = 0x08A244CC;
    constexpr unsigned gp = 0x08BB2120, camera = 0x09000000;
    auto &memory = runtime.memory();
    const auto stock = [](psprecomp::Runtime &, psprecomp::AllegrexContext &context) {
        context.pc = context.gpr[31];
    };
    runtime.register_function(far_clip, stock, "EU far clip");
    runtime.register_function(getter, stock, "EU LOD");
    memory.store32(far_clip, 0x03E00008);
    memory.store32(far_clip + 4, 0xE78C1E94);
    memory.store32(getter, 0x03E00008);
    memory.store32(getter + 4, 0xC780EA80);
    memory.store32(gp - 5504, std::bit_cast<unsigned>(0.8f));
    memory.store32(camera + 1960, std::bit_cast<unsigned>(1.25f));
    vcs::install_draw_distance_patch(runtime, {});
    vcs::VcsConfiguration config{};
    for (float multiplier : {1.f, 2.f, 1.f}) {
        config.draw_distance = {multiplier, multiplier};
        vcs::publish_graphics_configuration(config);
        psprecomp::AllegrexContext context{};
        context.gpr[28] = gp;
        context.gpr[16] = camera;
        context.gpr[31] = resume;
        context.fpr[12] = 500.0f;
        require(runtime.invoke_isolated_aot(far_clip, context) &&
                std::bit_cast<float>(memory.load32(gp + 7828)) == 500 * multiplier,
                "European far clip follows the live setting");
        require(runtime.invoke_isolated_aot(getter, context) &&
                std::abs(context.fpr[0] - 0.8f * multiplier) < 0.0001f,
                "European LOD follows the live setting without accumulation");
        context.gpr[31] = resume + 4;
        require(runtime.invoke_isolated_aot(getter, context) && context.fpr[0] == 0.8f,
                "Other callers continue to receive stock LOD");
    }
}
static void mipmap_parity() {
    // Scalar reference: clamp each of the four source texels independently
    // and round each channel once. Covers alpha and carry/rounding boundaries.
    for (unsigned width : {1,2,3,4,7,16,31,64,127,256})
    for (unsigned height : {1,2,3,5,8,17,32,129}) {
        std::uint32_t random = width * 65537 + height;
        std::vector<std::byte> source(std::size_t(width)*height*4);
        for (auto &byte : source) {
            random ^= random << 13; random ^= random >> 17; random ^= random << 5;
            byte = std::byte(random & 255);
        }
        auto expected = source;
        unsigned w = width, h = height, count = 1;
        std::size_t previous = 0;
        while (w > 1 || h > 1) {
            const auto nw = std::max(1u,w/2), nh = std::max(1u,h/2);
            const auto next = expected.size();
            expected.resize(next+std::size_t(nw)*nh*4);
            for (unsigned y=0;y<nh;++y) for (unsigned x=0;x<nw;++x) for (unsigned c=0;c<4;++c) {
                unsigned sum = 0;
                for (unsigned dy=0;dy<2;++dy) for (unsigned dx=0;dx<2;++dx)
                    sum += std::to_integer<unsigned>(expected[previous +
                        (std::size_t(std::min(h-1,2*y+dy))*w + std::min(w-1,2*x+dx))*4+c]);
                expected[next+(std::size_t(y)*nw+x)*4+c] = std::byte((sum+2)/4);
            }
            previous=next; w=nw; h=nh; ++count;
        }
        unsigned levels = 99;
        vcs::generate_graphics_mipmaps(source,width,height,levels);
        require(source==expected && levels==count,"mip pixels must match scalar reference at every level");
        vcs::generate_graphics_mipmaps(source,width,height,levels);
        require(source==expected && levels==count,"rebuilding a mip chain must be idempotent");
    }
}
int main() {
    const auto temp=std::filesystem::temp_directory_path()/ ("vcs-graphics-test-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    try {
        mipmap_parity();
        dx12_frame_providers();
        dx12_reserved_textures();
        european_draw_distance();
        {
            const auto q = vcs::dx12_upscale_dimensions(1920u, 1080u, 1.5f);
            require(q.target_width == 1280u && q.target_height == 720u &&
                    q.upscale_output_width == 1920u && q.upscale_output_height == 1080u &&
                    q.world_canvas_width == 1280u && q.world_canvas_height == 1152u &&
                    q.composed_canvas_width == 1920u && q.composed_canvas_height == 1728u,
                    "DX12 DLSS Quality reconstructs the full 512x320 world at 1920x1080");
            const auto b = vcs::dx12_upscale_dimensions(1920u, 1080u, 1.724f);
            require(b.target_width == 1114u && b.target_height == 626u &&
                    b.world_canvas_width == 1114u && b.world_canvas_height == 1002u &&
                    b.upscale_output_width == 1920u && b.upscale_output_height == 1080u,
                    "DX12 DLSS Balanced outputs 1920x1080");
            const auto dlaa = vcs::dx12_upscale_dimensions(1920u, 1080u, 1.0f);
            require(dlaa.target_width == 1920u && dlaa.target_height == 1080u &&
                    dlaa.upscale_output_width == 1920u && dlaa.upscale_output_height == 1080u &&
                    dlaa.world_canvas_width == 1920u && dlaa.world_canvas_height == 1728u,
                    "DX12 DLAA uses the same 1920x1080 region for input and output");
            // The GE copies U=[0,1], V=[0,5/8] onto the whole display. The
            // final row and column must sample pixels written by the resolve.
            for (const auto &d : {q, b, dlaa, vcs::dx12_upscale_dimensions(1366u, 768u, 1.5f),
                                 vcs::dx12_upscale_dimensions(3840u, 2160u, 1.724f),
                                 vcs::dx12_upscale_dimensions(480u, 272u, 1.0f)}) {
                require(d.world_canvas_width == d.target_width &&
                        d.world_canvas_height * 5 / 8 == d.target_height,
                        "The complete input must fit the world draw scissor");
                require(d.composed_canvas_width == d.upscale_output_width &&
                        d.composed_canvas_height * 5 <= d.upscale_output_height * 8 &&
                        (d.composed_canvas_height + 1) * 5 > d.upscale_output_height * 8,
                        "Sampling the GE world copy must not expose uninitialized canvas padding");
            }
        }
        std::filesystem::create_directory(temp);
        const auto ini=temp/"settings.ini", link=temp/"linked.ini";
        { std::ofstream f(ini); f << "; keep me\n[Game]\nDataDirectory=\"SSD library/VCS # PAL\"\n"
                                      "[Controls]\nMouseSensitivity=17\n[Textures]\nDirectory=custom-pack\n"
                                      "[Rendering]\nInternalMode=PSP ; keep this comment\nAnisotropy=1\n"
                                      "[Timing]\nFrameRate=30\n[Other]\nMySetting=hello\n"; }
        std::error_code link_error;
        std::filesystem::create_symlink(ini, link, link_error);
#if !defined(_WIN32)
        require(!link_error, "create app INI symlink");
#endif
        const auto &target = link_error ? ini : link;
        auto c=vcs::load_vcs_configuration(ini); auto s=vcs::graphics_settings_from(c);
        vcs::graphics_preset(s,2); s.frame_rate=0; s.distance={10,10};
        s.show_fps = true;
        s.rendering.smaa = true;
        s.rendering.fsr1 = vcs::Fsr1Quality::UltraQuality;
        s.rendering.dlss = vcs::DlssQuality::Off;
        s.rendering.frame_generation = true;
        s.volume = 85;
        s.aspect_mode = vcs::DisplayAspectMode::Stretch;
        s.upscale_filter = vcs::DisplayUpscaleFilter::Bilinear;
        s.invert_camera_y = true;
        std::string error;
        if (!vcs::save_graphics_settings(target, s, error)) throw std::runtime_error(error);
        if (!link_error) require(std::filesystem::is_symlink(link),"save preserves app INI symlink");
        auto loaded=vcs::load_vcs_configuration(ini);
        require(loaded.display.show_fps && loaded.audio.volume == 85 && loaded.controls.invert_camera_y &&
                loaded.display.aspect_mode == vcs::DisplayAspectMode::Stretch &&
                loaded.display.upscale_filter == vcs::DisplayUpscaleFilter::Bilinear,
                "pause options survive save and reload");
        require(loaded.timing.frame_rate==0 && loaded.rendering.texture_filter==vcs::TextureFilter::Bilinear && loaded.rendering.mipmapping==vcs::MipmapMode::On && loaded.rendering.mipmap_filter==vcs::MipmapFilter::Linear,"sampling and uncapped round trip");
        require(loaded.controls.mouse_sensitivity==17 && loaded.texture_directory=="custom-pack","unrelated settings preserved");
        require(loaded.game_data_directory == "SSD library/VCS # PAL", "menu saves preserve the SSD asset path");
        vcs::publish_graphics_configuration(loaded);
        const auto previous_response = vcs::vcs_mouse_camera_axis(3);
        s.mouse_sensitivity = 72;
        require(vcs::save_graphics_settings(target, s, error), "mouse sensitivity saves");
        loaded = vcs::load_vcs_configuration(ini);
        require(loaded.controls.mouse_sensitivity == 72, "mouse sensitivity survives restart");
        vcs::publish_graphics_configuration(loaded);
        const auto new_response = vcs::vcs_mouse_camera_axis(3);
        require(new_response > previous_response && vcs::vcs_mouse_camera_axis(-3) == -new_response &&
                vcs::vcs_mouse_camera_axis(0) == 0, "live sensitivity changes the mouse response");
        require(loaded.draw_distance.world==10 && loaded.draw_distance.lod==10,"10x distances survive save and reload");
        require(loaded.rendering.internal_resolution_mode==vcs::InternalResolutionMode::Desktop && loaded.rendering.anisotropic_filtering==16,"aliases updated");
        require(loaded.rendering.smaa && loaded.rendering.fsr1 == vcs::Fsr1Quality::UltraQuality,
                "FXAA and FSR 1 preset survive save and reload");
        require(loaded.rendering.dlss == vcs::DlssQuality::Off,
                "DLSS default survives save and reload");
        require(loaded.rendering.frame_generation,
                "frame generation survives save and reload");
        s.rendering.fsr1 = vcs::Fsr1Quality::Off;
        s.rendering.dlss = vcs::DlssQuality::Quality;
        require(vcs::save_graphics_settings(target, s, error), "DLSS quality saves");
        loaded = vcs::load_vcs_configuration(ini);
        require(loaded.rendering.dlss == vcs::DlssQuality::Quality &&
                loaded.rendering.fsr1 == vcs::Fsr1Quality::Off,
                "DLSS quality survives save and restart");
        s.rendering.fsr1 = vcs::Fsr1Quality::Quality;
        require(!vcs::save_graphics_settings(target, s, error) &&
                error.find("FSR 1") != std::string::npos,
                "FSR 1 and DLSS cannot be persisted together");
        s.rendering.fsr1 = vcs::Fsr1Quality::Off;
        auto window_copy = s;
        window_copy.rendering.backend = vcs::RenderingBackend::DirectX12;
        window_copy.rendering.dx12_window_copy = true;
        require(!vcs::validate_graphics_settings(window_copy, error),
                "DX12 window copy cannot be enabled with XeSS-FG");
        window_copy.rendering.frame_generation = false;
        require(!vcs::validate_graphics_settings(window_copy, error),
                "DX12 window copy cannot bypass the FXAA presentation pass");
        window_copy.rendering.smaa = false;
        window_copy.rendering.fsr1 = vcs::Fsr1Quality::Quality;
        window_copy.rendering.dlss = vcs::DlssQuality::Off;
        require(!vcs::validate_graphics_settings(window_copy, error),
                "DX12 window copy cannot bypass the FSR 1 presentation pass");
        window_copy.rendering.fsr1 = vcs::Fsr1Quality::Off;
        window_copy.rendering.internal_resolution_mode = vcs::InternalResolutionMode::Hd720;
        require(vcs::save_graphics_settings(target, window_copy, error), "DX12 window copy saves");
        const auto loaded_window_copy = vcs::load_vcs_configuration(ini).rendering;
        require(loaded_window_copy.dx12_window_copy,
                "DX12 window copy survives save and reload");
        const auto hd_size = vcs::resolve_internal_resolution(loaded_window_copy);
        require(loaded_window_copy.internal_resolution_mode == vcs::InternalResolutionMode::Hd720 &&
                hd_size.width == 1280 && hd_size.height == 720,
                "720p preset survives save and reload");
        require(vcs::save_graphics_settings(target, s, error), "restore direct presentation in fixture");
        const auto size=std::filesystem::file_size(ini);
        require(vcs::save_graphics_settings(target,s,error) && std::filesystem::file_size(ini)==size,"repeated save doesn't grow INI");
        std::ifstream in(ini); std::string contents((std::istreambuf_iterator<char>(in)),{});
        in.close();
        require(contents.find("keep this comment")!=std::string::npos && contents.find("MySetting=hello")!=std::string::npos,"comments and unknown settings preserved");
        for (float invalid : {0.99f,10.01f,std::numeric_limits<float>::quiet_NaN(),std::numeric_limits<float>::infinity()}) {
            s.distance={invalid,1};
            require(!vcs::save_graphics_settings(target,s,error) && std::filesystem::file_size(ini)==size,"invalid far clip cannot overwrite INI");
            s.distance={1,invalid};
            require(!vcs::save_graphics_settings(target,s,error) && std::filesystem::file_size(ini)==size,"invalid LOD cannot overwrite INI");
        }
        s=vcs::graphics_settings_from(loaded);
        require(!vcs::save_graphics_settings(temp/"missing"/"settings.ini",s,error),"write error reported");
        vcs::GeGpuDrawDescriptor d{}; d.texture_enabled=true;
        vcs::apply_graphics_sampling(d,s.rendering,false);
        require(d.texture_mipmap_enabled && d.texture_min_linear && d.texture_mag_linear && d.texture_mipmap_linear,"world policy applied");
        d={};d.texture_enabled=true;d.through=true;vcs::apply_graphics_sampling(d,s.rendering,false);
        require(!d.texture_mipmap_enabled && !d.texture_mag_linear,"HUD unchanged");
        d.through=false;vcs::apply_graphics_sampling(d,s.rendering,true);
        require(!d.texture_mipmap_enabled && !d.texture_mag_linear,"framebuffer effects unchanged");
        std::vector<std::byte> pixels(4*4*4,std::byte{200}); unsigned levels=1;
        vcs::generate_graphics_mipmaps(pixels,4,4,levels);
        require(levels==3 && pixels.size()==84 && pixels.back()==std::byte{200},"complete mip chain for un-mipped texture");
        vcs::GraphicsRealtimeClock clock; using Clock=vcs::GraphicsRealtimeClock::Clock;
        auto now=Clock::time_point{}; std::uint64_t guest=1000;clock.reset(guest,now);
        for (unsigned frame=1;frame<=500;++frame) clock.update(guest,now+std::chrono::microseconds(frame*2000));
        require(guest==1'001'000,"500 uncapped frames advance exactly one real second");
        clock.reset(guest,now+std::chrono::seconds(60));
        clock.update(guest,now+std::chrono::seconds(61));
        require(guest==2'001'000,"panel pause doesn't advance game clock");
        vcs::GraphicsFramePacer pacer;const auto start=Clock::time_point{};
        require(pacer.next(start,16683)==start,"first paced frame never waits");
        require(pacer.next(start+std::chrono::microseconds(8000),16683)==start+std::chrono::microseconds(16683),"fast frame waits only until its presentation deadline");
        require(pacer.next(start+std::chrono::microseconds(42000),16683)==start+std::chrono::microseconds(42000),"late frame cannot add another wait");
        require(pacer.next(start+std::chrono::microseconds(45000),16683)==start+std::chrono::microseconds(50049),"small overruns preserve the vblank phase");
        require(pacer.next(start+std::chrono::seconds(10),16683)==start+std::chrono::seconds(10),"large overrun skips expired vblanks");
        require(pacer.next(start+std::chrono::seconds(10),16683)==start+std::chrono::seconds(10)+std::chrono::microseconds(16683),"large overrun cannot replay a backlog");
        pacer.reset();
        auto wake=pacer.next(start,16683);
        for(unsigned i=1;i<=120;++i) {
            // A heavy rendered frame alternates with a cheap second vblank
            // in the stock 30-FPS loop; both must share the display phase.
            wake=pacer.next(wake+std::chrono::microseconds(i%2 ? 20000 : 2000),16683);
        }
        require(wake==start+std::chrono::microseconds(120*16683),"stock 30-FPS loop must not lose time after every heavy frame");
        pacer.reset();require(pacer.next(start+std::chrono::seconds(60),16683)==start+std::chrono::seconds(60),"resume resets the presentation deadline");
        require(pacer.next(start+std::chrono::seconds(60),33366)==start+std::chrono::seconds(60),"rate change resets deadline");
        std::filesystem::remove_all(temp);
        std::cout << "Graphics persistence, sampling, realtime clock passed\n";
        return 0;
    } catch(const std::exception &e) { std::cerr<<e.what()<<'\n'; std::filesystem::remove_all(temp);return 1; }
}
