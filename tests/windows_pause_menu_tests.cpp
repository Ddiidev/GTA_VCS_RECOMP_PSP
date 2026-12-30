#include "windows_pause_menu.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

void paint_page(const vcs::WindowsPauseMenu &menu, const std::filesystem::path &path = {}) {
    constexpr int width = 1280;
    constexpr int height = 720;
    constexpr int bytes = width * height * 4;
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biSizeImage = bytes;
    const HDC dc = CreateCompatibleDC(nullptr);
    require(dc != nullptr, "create menu drawing context");
    void *pixels = nullptr;
    const HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (!bitmap) {
        DeleteDC(dc);
        throw std::runtime_error("create menu drawing bitmap");
    }
    const auto previous = SelectObject(dc, bitmap);
    menu.draw(dc, width, height);
    GdiFlush();
    bool wrote_screenshot = true;
    if (!path.empty()) {
        BITMAPFILEHEADER file{};
        file.bfType = 0x4d42;
        file.bfOffBits = sizeof(file) + sizeof(info.bmiHeader);
        file.bfSize = file.bfOffBits + bytes;
        std::ofstream output(path, std::ios::binary);
        output.write(reinterpret_cast<const char *>(&file), sizeof(file));
        output.write(reinterpret_cast<const char *>(&info.bmiHeader), sizeof(info.bmiHeader));
        output.write(static_cast<const char *>(pixels), bytes);
        output.flush();
        wrote_screenshot = bool(output);
    }
    SelectObject(dc, previous);
    DeleteObject(bitmap);
    DeleteDC(dc);
    require(wrote_screenshot, "write menu screenshot");
}
} // namespace

int main(int argc, char **argv) {
    try {
        using vcs::PauseAction;
        vcs::WindowsPauseMenu menu(vcs::GraphicsSettings{});
        require(menu.key(VK_RETURN) == PauseAction::Resume, "Continue is first");
        menu.key(VK_DOWN);
        require(menu.key(VK_RETURN) == PauseAction::Map, "Map is second");
        menu.key(VK_DOWN);
        require(menu.key(VK_RETURN) == PauseAction::Statistics, "Statistics is third");
        menu.key(VK_DOWN);
        require(menu.key(VK_RETURN) == PauseAction::None, "open Options");
        menu.key('E');
        menu.key('E');
        menu.key('Q');
        menu.key(VK_DOWN);
        require(!menu.draft.show_fps, "FPS starts disabled");
        require(menu.pointer(800, 478, 960, 540, true) == PauseAction::None,
                "Apply is absent before edits");
        menu.key(VK_RETURN);
        require(menu.draft.show_fps, "FPS can be enabled with the keyboard");
        if (argc == 2) paint_page(menu, argv[1]);
        menu.pointer(800, 220, 960, 540, true);
        require(!menu.draft.show_fps, "FPS can be disabled with the mouse");
        require(menu.pointer(800, 478, 960, 540, true) == PauseAction::None,
                "Reverting an edit hides Apply");
        menu.key(VK_RETURN);
        menu.key(VK_TAB);
        require(menu.key(VK_RETURN) == PauseAction::Apply, "Apply is accessible by keyboard");
        menu.mark_applied(menu.draft);
        require(menu.pointer(800, 478, 960, 540, true) == PauseAction::None,
                "Successful apply hides the button");
        menu.key(VK_RIGHT);
        require(!menu.draft.show_fps, "Apply keeps the current category and row");
        require(menu.pointer(800, 478, 960, 540, true) == PauseAction::Apply,
                "Apply publishes settings from the edited category");
        menu.key(VK_ESCAPE);
        menu.key(VK_DOWN);
        menu.key(VK_DOWN);
        require(menu.key(VK_RETURN) == PauseAction::Legacy, "original menus open from the PC pause");
        menu.key(VK_DOWN);
        menu.key(VK_RETURN);
        require(menu.key(VK_RETURN) == PauseAction::Resume, "Exit shows a confirmation first");
        menu.key(VK_DOWN);
        require(menu.key(VK_RETURN) == PauseAction::Quit, "Exit can be confirmed");
        vcs::WindowsPauseMenu wide(vcs::GraphicsSettings{});
        require(wide.pointer(40, 214, 1200, 540, true) == PauseAction::None,
                "side margin is outside the pause menu");
        require(wide.pointer(420, 408, 1200, 540, true) == PauseAction::Legacy,
                "original menus remain clickable on a wide window");
        vcs::WindowsPauseMap map;
        const RECT standard_map = map.viewport(960, 540);
        const RECT wide_map = map.viewport(1200, 540);
        require(wide_map.left == standard_map.left + 120 && wide_map.right == standard_map.right + 120 &&
                    wide_map.top == standard_map.top && wide_map.bottom == standard_map.bottom,
                "the map keeps its proportions in a wide window");
        require(map.click(850, 414, 1200, 540) == vcs::MapAction::ZoomIn,
                "the map sidebar stays aligned with click targets in a wide window");
        vcs::GraphicsSettings fps_settings{};
        fps_settings.frame_rate = 120;
        vcs::WindowsPauseMenu fps_menu(fps_settings);
        for (const int key : {VK_DOWN, VK_DOWN, VK_DOWN, VK_RETURN, int{'E'}}) fps_menu.key(key);
        for (const unsigned expected : {200u, 240u, 0u, 30u, 60u, 120u}) {
            fps_menu.key(VK_RIGHT);
            require(fps_menu.draft.frame_rate == expected, "frame rate cycles forward through supported limits");
        }
        for (const unsigned expected : {60u, 30u, 0u, 240u, 200u, 120u}) {
            fps_menu.key(VK_LEFT);
            require(fps_menu.draft.frame_rate == expected, "frame rate can return to the original limit");
        }
        vcs::GraphicsSettings legacy_settings{};
        legacy_settings.legacy = vcs::LegacyPauseSettings{};
        vcs::WindowsPauseMenu legacy_menu(legacy_settings);
        for (const int key : {VK_DOWN, VK_DOWN, VK_DOWN, VK_RETURN, int{'Q'}}) legacy_menu.key(key);
        for (const int key : {VK_DOWN, VK_RIGHT, VK_DOWN, VK_RIGHT, VK_DOWN, VK_RIGHT, VK_DOWN, VK_LEFT})
            legacy_menu.key(key);
        require(legacy_menu.draft.legacy == vcs::LegacyPauseSettings{false, 320u, 2u, false},
                "PAL display controls edit subtitles, brightness, HUD and radar");
        require(!legacy_menu.host_settings_changed(), "PAL display controls leave host configuration out of Apply");
        legacy_menu.key(VK_TAB);
        require(legacy_menu.key(VK_RETURN) == PauseAction::Apply, "PAL edits can be applied from Accessibility");
        vcs::WindowsPauseMenu legacy_audio(legacy_settings);
        for (const int key : {VK_DOWN, VK_DOWN, VK_DOWN, VK_RETURN, int{'Q'}, int{'Q'}}) legacy_audio.key(key);
        for (const int key : {VK_DOWN, VK_LEFT, VK_DOWN, VK_RIGHT}) legacy_audio.key(key);
        require(legacy_audio.draft.legacy->music_volume == 104u && legacy_audio.draft.legacy->sfx_volume == 104u &&
                    !legacy_audio.host_settings_changed(),
                "PAL music and effects volumes stay independent from host master volume");
        legacy_audio.key(VK_DOWN);
        legacy_audio.key(VK_RIGHT);
        require(legacy_audio.draft.legacy->radio_station == 1u && !legacy_audio.draft.legacy->custom_tracks,
                "the PAL radio station can be changed in the PC pause");
        legacy_audio.key(VK_DOWN);
        legacy_audio.key(VK_RETURN);
        require(!legacy_audio.draft.legacy->custom_tracks,
                "custom tracks stay disabled when unavailable in the guest");
        legacy_audio.key(VK_DOWN);
        require(legacy_audio.key(VK_RETURN) == PauseAction::LegacyAudio,
                "the original audio page remains accessible");
        auto original_after = vcs::LegacyPauseSettings{};
        original_after.radar = 1u;
        original_after.music_volume = 72u;
        original_after.radio_station = 9u;
        original_after.custom_tracks = true;
        original_after.custom_tracks_available = true;
        legacy_audio.refresh_legacy_settings(original_after);
        require(legacy_audio.draft.legacy->radar == 1u && legacy_audio.draft.legacy->music_volume == 104u &&
                    legacy_audio.draft.legacy->radio_station == 1u && !legacy_audio.draft.legacy->custom_tracks,
                "return from an original page refreshes unchanged options and keeps pending PC menu edits");
        legacy_audio.key(VK_UP);
        legacy_audio.key(VK_RETURN);
        require(legacy_audio.draft.legacy->custom_tracks && legacy_audio.draft.legacy->radio_station == 9u,
                "enabling custom tracks switches off radio in the same draft");
        vcs::WindowsPauseMenu legacy_controls(legacy_settings);
        for (const int key : {VK_DOWN, VK_DOWN, VK_DOWN, VK_RETURN, VK_DOWN, VK_DOWN, VK_RIGHT, VK_DOWN, VK_RIGHT})
            legacy_controls.key(key);
        require(!legacy_controls.draft.legacy->control_scheme_one && !legacy_controls.draft.legacy->invert_aim &&
                    !legacy_controls.host_settings_changed(),
                "PAL control scheme and invert aim stay independent from the PC controls");
        legacy_controls.key(VK_DOWN);
        legacy_controls.key(VK_RIGHT);
        require(legacy_controls.draft.legacy->dpad_movement,
                "the PAL movement type is adjustable directly");
        legacy_controls.key(VK_DOWN);
        require(legacy_controls.key(VK_RETURN) == PauseAction::LegacyControls,
                "the button diagram opens the original controls page");
        vcs::WindowsPauseMenu controls(vcs::GraphicsSettings{});
        for (const auto key : {VK_DOWN, VK_DOWN, VK_DOWN, VK_RETURN}) controls.key(key);
        controls.key(VK_RIGHT);
        controls.key(VK_DOWN);
        controls.key(VK_RIGHT);
        controls.pointer(775, 140, 960, 540, true);
        controls.key(VK_RIGHT);
        require(controls.pointer(800, 478, 960, 540, true) == PauseAction::Apply &&
                controls.draft.mouse_sensitivity == 13u && controls.draft.invert_camera_y &&
                controls.draft.aspect_mode == vcs::DisplayAspectMode::Stretch,
                "Apply retains edits across categories");
        const std::array<std::wstring, 2> saves{L"Slot 1  ·  ocupado", L"Slot 2  ·  livre"};
        vcs::WindowsSaveSlots slots{saves, true};
        slots.key(VK_RETURN);
        require(slots.confirming && slots.result == -2, "occupied slot requires confirmation");
        slots.key(VK_ESCAPE);
        require(!slots.confirming && slots.result == -2, "cancel overwrite returns to slot list");
        slots.key(VK_DOWN);
        slots.key(VK_RETURN);
        require(slots.result == 1, "save picker returns the selected slot");
        vcs::GraphicsSettings graphics_settings{};
        graphics_settings.rendering.backend = vcs::RenderingBackend::Vulkan;
        graphics_settings.rendering.internal_resolution_mode = vcs::InternalResolutionMode::Custom;
        graphics_settings.rendering.internal_width = 2560;
        graphics_settings.rendering.internal_height = 1440;
        vcs::WindowsPauseMenu graphics(graphics_settings);
        for (const int key : {VK_DOWN, VK_DOWN, VK_DOWN, VK_RETURN, int{'E'}, int{'E'}})
            graphics.key(key);
        graphics.key(VK_LEFT);
        require(graphics.draft.rendering.internal_resolution_mode == vcs::InternalResolutionMode::Hd720,
                "720p preset is selectable in the graphics menu");
        graphics.key(VK_RIGHT);
        require(graphics.draft.rendering.internal_resolution_mode == vcs::InternalResolutionMode::Custom &&
                graphics.draft.rendering.internal_width == 2560 && graphics.draft.rendering.internal_height == 1440,
                "returning to custom keeps its dimensions");
        // The first graphics page shows eight rows.
        graphics.pointer(420, 285, 960, 540, true);
        graphics.pointer(420, 320, 960, 540, true);
        graphics.pointer(420, 355, 960, 540, true);
        require(graphics.draft.rendering.smaa && graphics.draft.rendering.anisotropic_filtering == 2 &&
                graphics.draft.rendering.fsr1 == vcs::Fsr1Quality::Balanced,
                "new graphics controls respond to mouse selection");
        vcs::GraphicsSettings dlss_settings{};
        dlss_settings.dlss_available = true;
        vcs::WindowsPauseMenu dlss_menu(dlss_settings);
        for (const int key : {VK_DOWN, VK_DOWN, VK_DOWN, VK_RETURN, int{'E'}, int{'E'}})
            dlss_menu.key(key);
        for (unsigned i = 0; i < 6; ++i) dlss_menu.key(VK_DOWN);
        dlss_menu.key(VK_RIGHT);
        require(dlss_menu.draft.rendering.dlss == vcs::DlssQuality::Balanced &&
                dlss_menu.draft.rendering.fsr1 == vcs::Fsr1Quality::Off,
                "Win32 DLSS selection enables its provider and clears FSR 1");
        paint_page(dlss_menu);
        vcs::GraphicsSettings unavailable_settings{};
        vcs::WindowsPauseMenu unavailable_menu(unavailable_settings);
        for (const int key : {VK_DOWN, VK_DOWN, VK_DOWN, VK_RETURN, int{'E'}, int{'E'}})
            unavailable_menu.key(key);
        for (unsigned i = 0; i < 6; ++i) unavailable_menu.key(VK_DOWN);
        unavailable_menu.key(VK_RIGHT);
        require(unavailable_menu.draft.rendering.dlss == vcs::DlssQuality::Off,
                "Win32 DLSS remains disabled without renderer support");
        vcs::GraphicsSettings frame_generation_settings{};
        frame_generation_settings.frame_generation_available = true;
        vcs::WindowsPauseMenu frame_generation_menu(frame_generation_settings);
        for (const int key : {VK_DOWN, VK_DOWN, VK_DOWN, VK_RETURN, int{'E'}, int{'E'}})
            frame_generation_menu.key(key);
        for (unsigned i = 0; i < 7; ++i) frame_generation_menu.key(VK_DOWN);
        frame_generation_menu.key(VK_RIGHT);
        require(frame_generation_menu.draft.rendering.frame_generation,
                "Win32 frame generation toggles when renderer support is available");
        vcs::GraphicsSettings dx12_copy_settings{};
        dx12_copy_settings.rendering.backend = vcs::RenderingBackend::DirectX12;
        dx12_copy_settings.rendering.dx12_ge_color = true;
        dx12_copy_settings.rendering.frame_generation = true;
        dx12_copy_settings.frame_generation_available = true;
        vcs::WindowsPauseMenu dx12_copy_menu(dx12_copy_settings);
        for (const int key : {VK_DOWN, VK_DOWN, VK_DOWN, VK_RETURN, int{'E'}, int{'E'}})
            dx12_copy_menu.key(key);
        for (unsigned i = 0; i < 13; ++i) dx12_copy_menu.key(VK_DOWN);
        dx12_copy_menu.key(VK_RIGHT);
        require(dx12_copy_menu.draft.rendering.dx12_window_copy &&
                !dx12_copy_menu.draft.rendering.frame_generation,
                "Win32 DX12 window copy disables XeSS-FG");
        paint_page(dx12_copy_menu);
        for (unsigned i = 0; i < 6; ++i) dx12_copy_menu.key(VK_UP);
        dx12_copy_menu.key(VK_RIGHT);
        require(!dx12_copy_menu.draft.rendering.dx12_window_copy &&
                dx12_copy_menu.draft.rendering.frame_generation,
                "Win32 XeSS-FG selects direct DX12 presentation");
        vcs::GraphicsSettings fg_fallback_settings{};
        fg_fallback_settings.rendering.backend = vcs::RenderingBackend::DirectX12;
        fg_fallback_settings.dlss_available = true;
        fg_fallback_settings.dlss_fg_supported = false;
        fg_fallback_settings.frame_generation_available = true;
        vcs::WindowsPauseMenu fg_fallback_menu(fg_fallback_settings);
        for (const int key : {VK_DOWN, VK_DOWN, VK_DOWN, VK_RETURN, int{'E'}, int{'E'}})
            fg_fallback_menu.key(key);
        for (unsigned i = 0; i < 7; ++i) fg_fallback_menu.key(VK_DOWN);
        fg_fallback_menu.key(VK_RIGHT);
        require(fg_fallback_menu.draft.rendering.frame_generation &&
                fg_fallback_menu.status.find(L"RTX 40/50") != std::wstring::npos &&
                fg_fallback_menu.status.find(L"XeSS-FG") != std::wstring::npos,
                "Win32 menu explains DLSS-FG hardware fallback to XeSS-FG on RTX 20/30");
        paint_page(fg_fallback_menu);
        fg_fallback_settings.dlss_fg_supported = true;
        vcs::WindowsPauseMenu dlss_fg_menu(fg_fallback_settings);
        for (const int key : {VK_DOWN, VK_DOWN, VK_DOWN, VK_RETURN, int{'E'}, int{'E'}})
            dlss_fg_menu.key(key);
        for (unsigned i = 0; i < 7; ++i) dlss_fg_menu.key(VK_DOWN);
        dlss_fg_menu.key(VK_RIGHT);
        require(dlss_fg_menu.draft.rendering.frame_generation &&
                dlss_fg_menu.status.empty(),
                "Win32 menu enables native DLSS-FG without fallback warning");
        paint_page(dlss_fg_menu);
        paint_page(unavailable_menu);
        paint_page(graphics, argc == 3 ? std::filesystem::path(argv[1]) : std::filesystem::path{});
        graphics.scroll(-5);
        graphics.pointer(420, 398, 960, 540, true);
        graphics.key(VK_DOWN);
        graphics.key(VK_RIGHT);
        require(graphics.draft.distance.world == 1.5f && graphics.draft.distance.lod == 1.5f,
                "Distance menu adjusts each multiplier independently");
        if (argc == 3) paint_page(graphics, argv[2]);
        std::cout << "Win32 pause order, keyboard, mouse, FPS and quit confirmation passed\n";
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
