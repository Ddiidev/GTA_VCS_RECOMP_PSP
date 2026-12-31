#include "display_window.hpp"
#include "dx12_presenter.hpp"
#include "frame_cadence.hpp"
#include "ge_gpu_backend.hpp"
#include "vcs_camera_input.hpp"
#include "vcs_config.hpp"
#include "vcs_runtime_log.hpp"
#include "vcs_vehicle_input.hpp"
#include "audio_output.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#if defined(__GNUC__) && defined(__x86_64__)
#include <immintrin.h>
#endif
#include "windows_pause_menu.hpp"

#include <chrono>
#include <condition_variable>
#include <thread>

namespace vcs {
namespace {

#if defined(__GNUC__) && defined(__x86_64__)
[[gnu::target("avx2")]]
std::size_t pack_rgba_avx2(const std::byte *source, std::uint32_t *output, std::size_t count) {
    // Each 128-bit lane holds four RGBA pixels. The DIB's fourth byte is unused.
    const auto order = _mm256_broadcastsi128_si256(
        _mm_setr_epi8(2, 1, 0, -1, 6, 5, 4, -1, 10, 9, 8, -1, 14, 13, 12, -1));
    const auto vector_count = count - count % 8;
    for (std::size_t index = 0; index < vector_count; index += 8) {
        const auto rgba = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(source + index * 4));
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(output + index), _mm256_shuffle_epi8(rgba, order));
    }
    return vector_count;
}
#endif

constexpr std::uint32_t kPspSelect = 0x000001u;
constexpr std::uint32_t kPspStart = 0x000008u;
constexpr std::uint32_t kPspUp = 0x000010u;
constexpr std::uint32_t kPspRight = 0x000020u;
constexpr std::uint32_t kPspDown = 0x000040u;
constexpr std::uint32_t kPspLeft = 0x000080u;
constexpr std::uint32_t kPspLTrigger = 0x000100u;
constexpr std::uint32_t kPspRTrigger = 0x000200u;
constexpr std::uint32_t kPspTriangle = 0x001000u;
constexpr std::uint32_t kPspCircle = 0x002000u;
constexpr std::uint32_t kPspCross = 0x004000u;
constexpr std::uint32_t kPspSquare = 0x008000u;

constexpr UINT kMessagePresent = WM_APP + 1u;
constexpr UINT kMessageResizeForSettings = WM_APP + 2u;
constexpr UINT kMessageFrameReady = WM_APP + 3u;

struct KeyBinding {
    int virtual_key;
    std::uint32_t psp_button;
};

// Shared keyboard bindings. Apply keys with different actions in a vehicle
// after reading the player's current vehicle context.
constexpr KeyBinding kKeyBindings[] = {
    {'F', kPspTriangle},       // Enter/exit vehicle
    {VK_RETURN, kPspTriangle},
    {VK_LCONTROL, kPspCircle},
    {'V', kPspSelect},
    {'2', kPspUp}, {VK_ADD, kPspUp},
    // The arrow keys stay on the D-pad: menus are navigated with them, and the
    // PSP D-pad is what the game's own front end reads.
    {VK_UP, kPspUp},           {VK_DOWN, kPspDown},
    {VK_LEFT, kPspLeft},       {VK_RIGHT, kPspRight},
    {VK_ESCAPE, kPspStart},    // Pause. Closing the window moved to Alt+F4.
    {VK_TAB, kPspSelect},
};

// WASD drives the analog stick rather than the D-pad, matching San Andreas.
constexpr int kMoveForward = 'W';
constexpr int kMoveBack = 'S';
constexpr int kMoveLeft = 'A';
constexpr int kMoveRight = 'D';


struct PresentedFrame {
    std::vector<std::uint32_t> pixels; // Top-down BGRX.
    std::uint32_t width{}, height{};
    std::uint64_t sequence{};
    std::chrono::steady_clock::time_point published_at{};
    bool generated{};
};

struct WindowState {
    std::mutex mutex;
    std::condition_variable ready_signal;
    std::condition_variable pause_signal;
    std::optional<WindowsPauseMenu> pause_menu;
    std::optional<WindowsPauseMenu> guest_pause_return_menu;
    std::optional<WindowsSaveSlots> save_slots;
    PauseAction pause_action{PauseAction::None};
    std::atomic<bool> pause_enabled{false};
    std::atomic<bool> pause_requested{false};
    std::atomic<bool> guest_pause_active{false};
    std::atomic<bool> guest_pause_back{false};
    std::atomic<std::uint32_t> guest_pause_button{0};
    std::atomic<int> guest_pause_panel{-1};
    std::atomic<bool> map_waypoint_requested{false};
    std::atomic<int> map_zoom_requested{0};
    std::atomic<unsigned> map_pan_keys{0};
    std::atomic<PauseMapFilter> map_filter{PauseMapFilter::None};
    WindowsPauseMap pause_map;
    enum class GuestPausePhase { Opening, Selecting, Viewing, ConfirmingLoad, Closing };
    GuestPausePhase guest_pause_phase{GuestPausePhase::Opening};
    std::atomic<unsigned> guest_pause_tab{};
    std::optional<unsigned> guest_legacy_start_tab;
    std::shared_ptr<const PresentedFrame> guest_content;
    unsigned guest_pause_steps{};
    unsigned guest_pause_pulse_ticks{};
    std::uint32_t blocked_legacy_buttons{};
    unsigned missed_map_draws{};
    std::shared_ptr<PresentedFrame> frame;
    std::shared_ptr<PresentedFrame> pending_real_frame;
    std::atomic<bool> frame_message_pending{false};
    std::mutex frame_event_mutex;
    HANDLE frame_ready_event{};
    HANDLE frame_timer{};
    std::chrono::steady_clock::time_point real_due{};
    std::chrono::steady_clock::time_point last_present{};
    std::uint64_t next_sequence{};
    std::uint64_t painted_sequence{};
    std::uint64_t painted_real{};
    std::uint64_t painted_midpoint{};
    std::atomic<HWND> window{nullptr};
    HWND pause_surface{};
    std::atomic<bool> dx12_pause_visible{false};
    std::atomic<bool> ready{false};
    std::atomic<bool> focused{false};
    std::atomic<bool> close_requested{false};
    // Raw mouse motion accumulated by the window thread and drained by the
    // guest's controller poll. Raw input rather than cursor position: the
    // cursor stops at the screen edge, and a camera that stops turning when
    // the pointer reaches the edge of a 3440-wide monitor is unusable.
    std::atomic<std::int32_t> mouse_dx{0};
    std::atomic<std::int32_t> mouse_dy{0};
    std::atomic<std::int32_t> wheel{0};
    // Set while a movie is on screen; see display_window_set_aspect_lock.
    // Atomic because the guest thread raises it and the window thread paints.
    std::atomic<bool> aspect_lock{false};
    bool mouse_captured{false};
    std::string status{"booting"};
    DisplayConfiguration configuration{};
    int client_width{480};
    int client_height{272};
    // Back buffer for WM_PAINT. Filling the window black and then stretching
    // into it directly made the whole client flash black every frame, which is
    // very visible once the client is desktop sized.
    HDC back_buffer_dc{nullptr};
    HBITMAP back_buffer_bitmap{nullptr};
    HGDIOBJ back_buffer_previous{nullptr};
    int back_buffer_width{};
    int back_buffer_height{};
    // Keep the message pump's dependencies alive until it has joined.
    std::jthread thread;
};

constexpr UINT_PTR kStatusTimer = 1u;
constexpr UINT_PTR kPausePadTimer = 2u;
constexpr int kLegacyPausePage = 100;

WindowState &window_state() {
    static WindowState state;
    return state;
}

std::shared_ptr<PresentedFrame> &staging_frame(std::uint32_t width, std::uint32_t height) {
    thread_local std::shared_ptr<PresentedFrame> frame;
    if (frame.use_count() != 1) frame = std::make_shared<PresentedFrame>();
    frame->width = width;
    frame->height = height;
    frame->generated = false;
    frame->pixels.resize(static_cast<std::size_t>(width) * height);
    return frame;
}

void cancel_interpolated_frame(WindowState &state) {
    if (!state.pending_real_frame) return;
    CancelWaitableTimer(state.frame_timer);
    state.pending_real_frame.reset();
}

bool window_paint_diagnostics() noexcept {
    static const bool enabled = [] {
        const char *value = std::getenv("PSPRECOMP_WIN32_PAINT_DIAG");
        return value && value[0] && value[0] != '0';
    }();
    return enabled;
}

void number_published_frame(WindowState &state, PresentedFrame &frame) noexcept {
    frame.sequence = ++state.next_sequence;
    if (window_paint_diagnostics()) frame.published_at = std::chrono::steady_clock::now();
}

struct PublishTiming {
    using Clock = std::chrono::steady_clock;
    Clock::time_point entry{}, pack_started{}, pack_finished{};
};

bool window_publish_diagnostics() noexcept {
    static const bool enabled = [] {
        const char *value = std::getenv("PSPRECOMP_WIN32_PUBLISH_DIAG");
        return value && value[0] && value[0] != '0';
    }();
    return enabled;
}

bool request_frame_paint(WindowState &state, HWND window) noexcept {
    {
        std::lock_guard lock(state.frame_event_mutex);
        if (state.frame_ready_event) return SetEvent(state.frame_ready_event) != FALSE;
        if (state.window.load(std::memory_order_acquire) != window) return false;
    }
    // Keep the message path if the window thread could not allocate an event.
    if (state.frame_message_pending.exchange(true, std::memory_order_relaxed)) return true;
    if (PostMessageW(window, kMessageFrameReady, 0, 0)) return true;
    state.frame_message_pending.store(false, std::memory_order_relaxed);
    return false;
}

void publish_frame(WindowState &state, HWND window, std::shared_ptr<PresentedFrame> &frame,
                   const PublishTiming *timing = nullptr) {
    using Clock = PublishTiming::Clock;
    const auto before_lock = timing ? Clock::now() : Clock::time_point{};
    auto acquired = before_lock;
    {
        std::lock_guard lock(state.mutex);
        if (timing) acquired = Clock::now();
        cancel_interpolated_frame(state);
        number_published_frame(state, *frame);
        state.frame.swap(frame);
    }
    const auto before_notify = timing ? Clock::now() : Clock::time_point{};
    const bool notified = request_frame_paint(state, window);
    if (timing) {
        const auto end = Clock::now();
        if (end - timing->entry >= std::chrono::milliseconds(8)) {
            const auto us = [](Clock::duration duration) {
                return static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(duration).count());
            };
            std::fprintf(stderr,
                "[win32-publish-timing] timestamp_us=%lld prep_us=%lld pack_us=%lld schedule_us=%lld "
                "lock_us=%lld held_us=%lld notify_us=%lld total_us=%lld message=%u\n",
                us(end.time_since_epoch()), us(timing->pack_started - timing->entry),
                us(timing->pack_finished - timing->pack_started), us(before_lock - timing->pack_finished),
                us(acquired - before_lock), us(before_notify - acquired), us(end - before_notify),
                us(end - timing->entry), static_cast<unsigned>(notified));
        }
    }
}

bool key_down(int virtual_key) noexcept {
    return (GetAsyncKeyState(virtual_key) & 0x8000) != 0;
}

bool use_scripted_input() noexcept {
    static const bool enabled = [] {
        const char *value = std::getenv("PSPRECOMP_TEST_SCRIPTED_INPUT");
        return value != nullptr && *value == '1';
    }();
    return enabled;
}

// XInput, loaded at run time. Linking it would make the executable refuse to
// start on a machine without the redistributable, for a feature that is
// optional by definition -- a missing gamepad is not an error.
struct XInputGamepad {
    std::uint16_t buttons;
    std::uint8_t left_trigger;
    std::uint8_t right_trigger;
    std::int16_t lx, ly, rx, ry;
};
struct XInputStatePacket {
    std::uint32_t packet;
    XInputGamepad gamepad;
};
using PfnXInputGetState = std::uint32_t(WINAPI *)(std::uint32_t, XInputStatePacket *);

constexpr std::uint16_t kPadDpadUp = 0x0001u;
constexpr std::uint16_t kPadDpadDown = 0x0002u;
constexpr std::uint16_t kPadDpadLeft = 0x0004u;
constexpr std::uint16_t kPadDpadRight = 0x0008u;
constexpr std::uint16_t kPadStart = 0x0010u;
constexpr std::uint16_t kPadBack = 0x0020u;
constexpr std::uint16_t kPadLeftShoulder = 0x0100u;
constexpr std::uint16_t kPadRightShoulder = 0x0200u;
constexpr std::uint16_t kPadA = 0x1000u;
constexpr std::uint16_t kPadB = 0x2000u;
constexpr std::uint16_t kPadX = 0x4000u;
constexpr std::uint16_t kPadY = 0x8000u;

std::uint32_t psp_pad_buttons(std::uint16_t buttons) noexcept {
    constexpr std::pair<std::uint16_t, std::uint32_t> mapping[]{
        {kPadA, kPspCross}, {kPadB, kPspCircle}, {kPadX, kPspSquare}, {kPadY, kPspTriangle},
        {kPadBack, kPspSelect}, {kPadLeftShoulder, kPspLTrigger}, {kPadRightShoulder, kPspRTrigger},
        {kPadDpadUp, kPspUp}, {kPadDpadDown, kPspDown}, {kPadDpadLeft, kPspLeft}, {kPadDpadRight, kPspRight}
    };
    std::uint32_t result = 0;
    for (const auto &[pad, psp] : mapping)
        if (buttons & pad) result |= psp;
    return result;
}

[[nodiscard]] PfnXInputGetState xinput_get_state() noexcept {
    // Newest first: 1_4 ships with Windows 8 and later, 9_1_0 is the version
    // present on every machine since Vista, and 1_3 covers the old SDK
    // redistributable.
    static PfnXInputGetState resolved = [] () -> PfnXInputGetState {
        for (const wchar_t *name : {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"}) {
            if (HMODULE module = LoadLibraryW(name)) {
                if (auto function = reinterpret_cast<PfnXInputGetState>(
                        reinterpret_cast<void *>(GetProcAddress(module, "XInputGetState"))))
                    return function;
            }
        }
        return nullptr;
    }();
    return resolved;
}

// Analog sticks arrive as signed 16-bit and leave as the PSP's 0..255 with 128
// at rest. The dead zone is applied before the rescale so the rest position is
// exactly 128 rather than a value that drifts by a unit or two.
[[nodiscard]] std::uint8_t stick_to_psp(std::int16_t value, bool invert) noexcept {
    constexpr int kDeadZone = 7849;  // XInput's own documented left-stick figure
    int magnitude = std::abs(static_cast<int>(value));
    if (magnitude <= kDeadZone) return 128u;
    magnitude = (magnitude - kDeadZone) * 32767 / (32767 - kDeadZone);
    int signed_value = value < 0 ? -magnitude : magnitude;
    if (invert) signed_value = -signed_value;
    return static_cast<std::uint8_t>(std::clamp(128 + signed_value * 127 / 32767, 0, 255));
}

int legacy_configured_scale() {
    const char *text = std::getenv("PSPRECOMP_WINDOW_SCALE");
    if (text == nullptr || *text == '\0') return 0;
    char *end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (end == text || *end != '\0' || value < 1 || value > 16) return 0;
    return static_cast<int>(value);
}

void resolve_client_size(WindowState &state) {
    const int desktop_width = std::max(1, GetSystemMetrics(SM_CXSCREEN));
    const int desktop_height = std::max(1, GetSystemMetrics(SM_CYSCREEN));

    if (state.configuration.fullscreen ||
        state.configuration.resolution_mode == DisplayResolutionMode::Desktop) {
        state.client_width = desktop_width;
        state.client_height = desktop_height;
    } else if (state.configuration.resolution_mode == DisplayResolutionMode::Custom) {
        state.client_width = static_cast<int>(state.configuration.custom_width);
        state.client_height = static_cast<int>(state.configuration.custom_height);
    } else {
        state.client_width = 480;
        state.client_height = 272;
    }

    // Backwards compatibility with the stage scripts that predate VCSNative.ini.
    // An explicit legacy scale overrides the windowed client dimensions only.
    if (!state.configuration.fullscreen) {
        const int legacy_scale = legacy_configured_scale();
        if (legacy_scale != 0) {
            state.client_width = 480 * legacy_scale;
            state.client_height = 272 * legacy_scale;
        }
    }
}

void resize_for_settings(HWND window, WindowState &state) {
    DisplayConfiguration display;
    int width{}, height{};
    {
        const std::lock_guard guard(state.mutex);
        resolve_client_size(state);
        display = state.configuration;
        width = state.client_width;
        height = state.client_height;
    }
    MONITORINFO monitor{sizeof(monitor)};
    if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) return;
    const DWORD style = display.fullscreen ? WS_POPUP : WS_OVERLAPPEDWINDOW;
    SetWindowLongPtrW(window, GWL_STYLE, style | WS_VISIBLE);
    RECT bounds = monitor.rcMonitor;
    if (!display.fullscreen) {
        bounds = {0, 0, width, height};
        AdjustWindowRect(&bounds, style, FALSE);
        const int frame_width = std::min(bounds.right - bounds.left, monitor.rcWork.right - monitor.rcWork.left);
        const int frame_height = std::min(bounds.bottom - bounds.top, monitor.rcWork.bottom - monitor.rcWork.top);
        const int x = monitor.rcWork.left + (monitor.rcWork.right - monitor.rcWork.left - frame_width) / 2;
        const int y = monitor.rcWork.top + (monitor.rcWork.bottom - monitor.rcWork.top - frame_height) / 2;
        bounds = {x, y, x + frame_width, y + frame_height};
    }
    SetWindowPos(window, nullptr, bounds.left, bounds.top, bounds.right - bounds.left,
        bounds.bottom - bounds.top, SWP_NOACTIVATE | SWP_NOZORDER | SWP_FRAMECHANGED);
}

LRESULT CALLBACK window_procedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam);

void request_map_action(WindowState &state, MapAction action) {
    switch (action) {
    case MapAction::Waypoint: state.map_waypoint_requested.store(true); break;
    case MapAction::Extras: state.map_filter.store(PauseMapFilter::Extras); break;
    case MapAction::Empire: state.map_filter.store(PauseMapFilter::Empire); break;
    case MapAction::ZoomIn: state.map_zoom_requested.fetch_add(1); break;
    case MapAction::ZoomOut: state.map_zoom_requested.fetch_sub(1); break;
    case MapAction::None: break;
    }
}

LRESULT CALLBACK pause_surface_procedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    switch (message) {
    case WM_PAINT:
    case WM_ERASEBKGND:
    case WM_SETCURSOR:
    case WM_MOUSEMOVE:
    case WM_LBUTTONUP:
    case WM_MOUSEWHEEL:
        return window_procedure(window, message, wparam, lparam);
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    default:
        return DefWindowProcW(window, message, wparam, lparam);
    }
}

void place_pause_surface(HWND window, WindowState &state) {
    RECT client{};
    POINT origin{};
    if (!GetClientRect(window, &client) || !ClientToScreen(window, &origin)) return;
    SetWindowPos(state.pause_surface, HWND_TOP, origin.x, origin.y, client.right, client.bottom,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
}

HWND presentation_window(HWND window, WindowState &state) {
    if (!state.dx12_pause_visible.load()) {
        if (state.pause_surface && IsWindowVisible(state.pause_surface))
            ShowWindow(state.pause_surface, SW_HIDE);
        return window;
    }
    // DWM can keep a fullscreen flip-model surface visible after the swapchain
    // is released. Give the GDI menu its own composition surface above it.
    if (!state.pause_surface) {
        state.pause_surface = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            L"VCSNativePauseSurface", L"", WS_POPUP, 0, 0, 0, 0, window, nullptr,
            GetModuleHandleW(nullptr), nullptr);
        if (!state.pause_surface) return window;
    }
    if (!IsWindowVisible(state.pause_surface) && !IsIconic(window)) place_pause_surface(window, state);
    return state.pause_surface;
}

void invalidate_presentation(HWND window, const WindowState &state) {
    const HWND surface = state.dx12_pause_visible.load() ? state.pause_surface : nullptr;
    InvalidateRect(surface ? surface : window, nullptr, FALSE);
}

unsigned map_pan_key(WPARAM key) noexcept {
    return key >= VK_LEFT && key <= VK_DOWN ? 1u << (key - VK_LEFT) : 0u;
}

void poll_pause_pad(HWND window, WindowState &state) {
    if (use_scripted_input()) return;
    XInputStatePacket pad{};
    const auto read = xinput_get_state();
    static std::uint16_t previous_buttons{};
    const auto buttons = read && read(0u, &pad) == 0u ? pad.gamepad.buttons : std::uint16_t{};
    const auto pressed = buttons & ~std::exchange(previous_buttons, buttons);
    if (!pressed || !state.focused.load() || !state.pause_enabled.load()) return;

    const std::lock_guard lock(state.mutex);
    const auto panel = state.guest_pause_panel.load();
    const bool map = panel == 0;
    const bool in_pause = state.pause_menu || state.save_slots || state.guest_pause_active.load();
    const auto send = [&](WPARAM key) { PostMessageW(window, WM_KEYDOWN, key, 1); };
    if (pressed & kPadStart) send(VK_ESCAPE);
    else if (in_pause && panel != kLegacyPausePage) {
        if (pressed & kPadB) send(VK_ESCAPE);
        if (pressed & kPadA) send(VK_RETURN);
        if (pressed & kPadLeftShoulder) send(map ? VK_OEM_MINUS : 'Q');
        if (pressed & kPadRightShoulder) send(map ? VK_OEM_PLUS : 'E');
        if (pressed & kPadX) send(map ? 'E' : VK_TAB);
        if (map && (pressed & kPadY)) send('L');
        if (!map && !state.guest_pause_active.load()) {
            if (pressed & kPadDpadUp) send(VK_UP);
            if (pressed & kPadDpadDown) send(VK_DOWN);
            if (pressed & kPadDpadLeft) send(VK_LEFT);
            if (pressed & kPadDpadRight) send(VK_RIGHT);
        }
    }
}

void paint_guest_page(HDC dc, int width, int height, unsigned page, const WindowsPauseMap &map,
                      const std::shared_ptr<const PresentedFrame> &content) {
    const bool is_map = page == 0u;
    const bool legacy = page == kLegacyPausePage;
    if (is_map) {
        map.draw(dc, width, height);
    } else if (legacy) {
        draw_pause_background(dc, width, height, L"Menus do jogo",
            L"Setas Navegar     Enter Confirmar     Backspace Cancelar     Esc Pausa do PC");
    } else {
        const bool loading_save = page == 2u;
        draw_pause_background(dc, width, height, loading_save ? L"Carregar jogo" : L"Estatísticas",
            loading_save ? L"Abrindo os jogos salvos…     Esc Voltar" : L"↑ ↓ Percorrer     Esc Voltar");
    }

    if (!content) {
        if (is_map) {
            const RECT area = map.viewport(width, height);
            const auto saved = SaveDC(dc);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(228, 247, 238));
            RECT message = area;
            DrawTextW(dc, L"Preparando mapa…", -1, &message, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            if (saved) RestoreDC(dc, saved);
        }
        return;
    }

    RECT area{};
    RECT image{};
    if (is_map) {
        area = map.viewport(width, height);
        image = map.guest_frame(width, height);
    } else if (legacy) {
        const int available_height = height * 74 / 100;
        const int view_width = std::min(width * 94 / 100, MulDiv(available_height, content->width, content->height));
        const int view_height = MulDiv(view_width, content->height, content->width);
        const int left = (width - view_width) / 2;
        const int top = height * 17 / 100 + (available_height - view_height) / 2;
        area = image = {left, top, left + view_width, top + view_height};
    } else {
        const int top = height * 23 / 100;
        const int available_height = height * 68 / 100;
        const int max_frame_height = MulDiv(available_height, 360, 298);
        const int view_width = std::min(width * 82 / 100, MulDiv(max_frame_height, content->width, content->height));
        const int frame_height = MulDiv(view_width, content->height, content->width);
        const int left = (width - view_width) / 2;
        image = {left, top, left + view_width, top + frame_height};
        area = {left, top, left + view_width, top + MulDiv(frame_height, 298, 360)};
    }

    const int clip = SaveDC(dc);
    if (!clip) return;
    IntersectClipRect(dc, area.left, area.top, area.right, area.bottom);
    if (!is_map && !legacy) {
        ExcludeClipRect(dc, image.left, image.top, image.left + (image.right - image.left) / 5,
                       image.top + (image.bottom - image.top) / 6);
    }
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = static_cast<LONG>(content->width);
    info.bmiHeader.biHeight = -static_cast<LONG>(content->height);
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    SetStretchBltMode(dc, COLORONCOLOR);
    StretchDIBits(dc, image.left, image.top, image.right - image.left, image.bottom - image.top,
                  0, 0, content->width, content->height, content->pixels.data(), &info, DIB_RGB_COLORS, SRCCOPY);
    RestoreDC(dc, clip);
}

LRESULT CALLBACK window_procedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    WindowState &state = window_state();
    switch (message) {
    case kMessageFrameReady: {
        state.frame_message_pending.store(false, std::memory_order_relaxed);
        using Clock = PublishTiming::Clock;
        const bool trace = window_publish_diagnostics();
        const auto start = trace ? Clock::now() : Clock::time_point{};
        InvalidateRect(presentation_window(window, state), nullptr, FALSE);
        if (trace) {
            const auto end = Clock::now();
            if (end - start >= std::chrono::milliseconds(8)) {
                const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(end.time_since_epoch());
                const auto spent = std::chrono::duration_cast<std::chrono::microseconds>(end - start);
                std::fprintf(stderr, "[win32-invalidate-timing] timestamp_us=%lld invalidate_us=%lld\n",
                             static_cast<long long>(stamp.count()), static_cast<long long>(spent.count()));
            }
        }
        return 0;
    }
    case kMessagePresent:
        InvalidateRect(presentation_window(window, state), nullptr, FALSE);
        return 0;
    case kMessageResizeForSettings:
        resize_for_settings(window, state);
        return 0;
    case WM_WINDOWPOSCHANGED:
        if (state.pause_surface && state.dx12_pause_visible.load() && !IsIconic(window))
            place_pause_surface(window, state);
        break;
    case WM_SETFOCUS:
        state.focused.store(true, std::memory_order_relaxed);
        return 0;
    case WM_KILLFOCUS:
        state.focused.store(false, std::memory_order_relaxed);
        state.map_pan_keys.store(0);
        state.mouse_dx.store(0, std::memory_order_relaxed);
        state.mouse_dy.store(0, std::memory_order_relaxed);
        state.wheel.store(0, std::memory_order_relaxed);
        return 0;
    case WM_KEYDOWN:
        if (use_scripted_input()) return 0;
        {
            const std::lock_guard guard(state.mutex);
            if (state.save_slots) {
                const bool repeat = (lparam & (1LL << 30)) != 0;
                if (state.save_slots->result == -2 &&
                    !(repeat && (wparam == VK_RETURN || wparam == VK_SPACE)))
                    state.save_slots->key(wparam);
                state.pause_signal.notify_one();
                invalidate_presentation(window, state);
            } else if (state.pause_menu) {
                if (state.pause_action == PauseAction::None)
                    state.pause_action = state.pause_menu->key(wparam);
                state.pause_signal.notify_one();
                invalidate_presentation(window, state);
            } else if (state.guest_pause_active.load()) {
                if (state.guest_pause_panel.load() == 0) state.map_pan_keys.fetch_or(map_pan_key(wparam));
                if ((lparam & (1LL << 30)) == 0) {
                    if (wparam == VK_ESCAPE) state.guest_pause_back.store(true);
                    else if (state.guest_pause_panel.load() == 0)
                        request_map_action(state, state.pause_map.key(wparam));
                    invalidate_presentation(window, state);
                }
            } else if (wparam == VK_ESCAPE && (lparam & (1LL << 30)) == 0 &&
                       state.pause_enabled.load() && !state.aspect_lock.load()) {
                state.pause_requested.store(true);
            }
        }
        return 0;
    case WM_KEYUP:
        state.map_pan_keys.fetch_and(~map_pan_key(wparam));
        return 0;
    case WM_MOUSEMOVE:
    case WM_LBUTTONUP: {
        if (use_scripted_input()) return 0;
        const std::lock_guard guard(state.mutex);
        if (state.save_slots) {
            RECT client{};
            GetClientRect(window, &client);
            if (state.save_slots->result == -2)
                state.save_slots->pointer(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam), client.right, client.bottom,
                                          message == WM_LBUTTONUP);
            state.pause_signal.notify_one();
            invalidate_presentation(window, state);
            return 0;
        }
        if (state.guest_pause_panel.load() == 0 && message == WM_LBUTTONUP) {
            RECT client{};
            GetClientRect(window, &client);
            if (client.right > 0 && client.bottom > 0) {
                request_map_action(state, state.pause_map.click(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam),
                                                                 client.right, client.bottom));
                invalidate_presentation(window, state);
            }
            return 0;
        }
        if (!state.pause_menu || state.pause_action != PauseAction::None) break;
        RECT client{};
        GetClientRect(window, &client);
        state.pause_action = state.pause_menu->pointer(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam),
            client.right, client.bottom, message == WM_LBUTTONUP);
        state.pause_signal.notify_one();
        invalidate_presentation(window, state);
        return 0;
    }
    case WM_INPUT: {
        // Raw mouse deltas. Sized from the message rather than assumed: the
        // header is followed by a union whose size differs between builds.
        UINT size = 0u;
        GetRawInputData(reinterpret_cast<HRAWINPUT>(lparam), RID_INPUT, nullptr,
                        &size, sizeof(RAWINPUTHEADER));
        if (size != 0u && size <= 256u) {
            alignas(8) std::byte buffer[256];
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lparam), RID_INPUT, buffer,
                                &size, sizeof(RAWINPUTHEADER)) == size) {
                const RAWINPUT *raw = reinterpret_cast<const RAWINPUT *>(buffer);
                if (raw->header.dwType == RIM_TYPEMOUSE &&
                    (raw->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
                    state.mouse_dx.fetch_add(raw->data.mouse.lLastX, std::memory_order_relaxed);
                    state.mouse_dy.fetch_add(raw->data.mouse.lLastY, std::memory_order_relaxed);
                }
            }
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        if (use_scripted_input()) return 0;
        const std::lock_guard guard(state.mutex);
        if (state.pause_menu) {
            if (state.pause_action == PauseAction::None) {
                state.pause_menu->scroll(GET_WHEEL_DELTA_WPARAM(wparam) / WHEEL_DELTA);
                invalidate_presentation(window, state);
            }
            return 0;
        }
        if (state.guest_pause_panel.load() == 0) {
            state.map_zoom_requested.fetch_add(GET_WHEEL_DELTA_WPARAM(wparam) / WHEEL_DELTA);
            return 0;
        }
        state.wheel.fetch_add(GET_WHEEL_DELTA_WPARAM(wparam) / WHEEL_DELTA,
                              std::memory_order_relaxed);
        return 0;
    }
    case WM_SETCURSOR:
        // Hide the pointer over the client area: the mouse is aiming the
        // camera, not pointing at anything. Answering WM_SETCURSOR rather than
        // calling ShowCursor avoids its counter, which has to be balanced
        // exactly and leaves the cursor invisible everywhere if it is not.
        // The non-client area keeps its arrow so the title bar stays usable.
        if (LOWORD(lparam) == HTCLIENT) {
            const std::lock_guard guard(state.mutex);
            const bool menu_pointer = state.pause_menu || state.save_slots || state.guest_pause_panel.load() == 0;
            SetCursor(menu_pointer ? LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)) : nullptr);
            return TRUE;
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_TIMER: {
        if (wparam == kPausePadTimer) {
            poll_pause_pad(window, state);
            return 0;
        }
        if (wparam != kStatusTimer) break;
        std::wstring title = L"VCSNative — GTA: Vice City Stories — ";
        DisplayUpscaleFilter upscale_filter{};
        {
            std::lock_guard<std::mutex> guard(state.mutex);
            title.append(state.status.begin(), state.status.end());
            upscale_filter = state.configuration.upscale_filter;
        }
        title += L" — ";
        title += std::to_wstring(state.client_width);
        title += L"x";
        title += std::to_wstring(state.client_height);
        title += upscale_filter == DisplayUpscaleFilter::Bilinear
                     ? L" bilinear" : L" nearest";
        SetWindowTextW(window, title.c_str());
        return 0;
    }
    case WM_PAINT: {
        using Clock = std::chrono::steady_clock;
        const bool trace_paint = window_paint_diagnostics();
        const auto paint_now = [trace_paint] { return trace_paint ? Clock::now() : Clock::time_point{}; };
        const auto paint_entry = paint_now();
        PAINTSTRUCT paint{};
        HDC window_context = BeginPaint(window, &paint);
        const auto paint_begin = paint_now();
        RECT client{};
        GetClientRect(window, &client);
        // Once DirectX 12 owns presentation there is no GDI back buffer to
        // repaint. Begin/EndPaint still validates the update region; DWM keeps
        // the last flip-model swapchain image visible between presents.
        if (dx12_presenter_active() && !state.dx12_pause_visible.load()) {
            EndPaint(window, &paint);
            return 0;
        }
        const int client_w = std::max(1L, client.right - client.left);
        const int client_h = std::max(1L, client.bottom - client.top);
        if (state.back_buffer_dc == nullptr || state.back_buffer_width != client_w ||
            state.back_buffer_height != client_h) {
            if (state.back_buffer_dc != nullptr) {
                SelectObject(state.back_buffer_dc, state.back_buffer_previous);
                DeleteObject(state.back_buffer_bitmap);
                DeleteDC(state.back_buffer_dc);
            }
            state.back_buffer_dc = CreateCompatibleDC(window_context);
            state.back_buffer_bitmap =
                CreateCompatibleBitmap(window_context, client_w, client_h);
            state.back_buffer_previous =
                SelectObject(state.back_buffer_dc, state.back_buffer_bitmap);
            state.back_buffer_width = client_w;
            state.back_buffer_height = client_h;
        }
        HDC context = state.back_buffer_dc != nullptr ? state.back_buffer_dc : window_context;
        bool copied = false;
        std::shared_ptr<const PresentedFrame> painted;
        const auto before_lock = paint_now();
        std::unique_lock lock(state.mutex);
        const auto after_lock = paint_now();
        Clock::time_point draw_start{}, draw_end{};
        if (state.save_slots) {
            state.save_slots->draw(context, client_w, client_h);
        } else if (state.pause_menu) {
            state.pause_menu->draw(context, client_w, client_h);
        } else if (state.guest_pause_active.load()) {
            const auto page = state.guest_pause_tab.load();
            const auto map = state.pause_map;
            const auto content = state.guest_content;
            lock.unlock();
            paint_guest_page(context, client_w, client_h, page, map, content);
        } else if (state.frame && !state.frame->pixels.empty()) {
            const auto frame = state.frame;
            const auto config = state.configuration;
            lock.unlock();
            static const bool direct_blit = [] {
                const char *value = std::getenv("PSPRECOMP_WIN32_DIRECT_BLIT");
                return value && value[0] == '1';
            }();
            if (direct_blit) context = window_context;
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth = static_cast<LONG>(frame->width);
            // Negative height selects a top-down DIB, matching our row order.
            info.bmiHeader.biHeight = -static_cast<LONG>(frame->height);
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            info.bmiHeader.biCompression = BI_RGB;
            FillRect(context, &client, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            auto output = calculate_presentation_rectangle(
                static_cast<std::uint32_t>(std::max(0L, client.right - client.left)),
                static_cast<std::uint32_t>(std::max(0L, client.bottom - client.top)),
                frame->width, frame->height,
                state.aspect_lock.load(std::memory_order_relaxed)
                    ? DisplayAspectMode::Preserve
                    : config.aspect_mode,
                config.integer_scale);
            // HALFTONE is expensive and buys nothing when the blit is 1:1,
            // which is the normal case once the internal target matches the
            // client size.
            const bool scaling = output.width != static_cast<int>(frame->width) ||
                                 output.height != static_cast<int>(frame->height);
            const bool smooth_scaling = config.upscale_filter == DisplayUpscaleFilter::Bilinear;
            if (scaling && smooth_scaling) {
                SetStretchBltMode(context, HALFTONE);
                SetBrushOrgEx(context, 0, 0, nullptr);
            } else {
                SetStretchBltMode(context, COLORONCOLOR);
            }
            draw_start = paint_now();
            const int scanlines = StretchDIBits(context,
                          output.x, output.y, output.width, output.height,
                          0, 0, static_cast<int>(frame->width), static_cast<int>(frame->height),
                          frame->pixels.data(), &info, DIB_RGB_COLORS, SRCCOPY);
            draw_end = paint_now();
            copied = scanlines > 0;
            painted = frame;
        } else {
            FillRect(context, &client, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            const std::wstring message(state.status.begin(), state.status.end());
            SetBkMode(context, TRANSPARENT);
            SetTextColor(context, RGB(200, 200, 200));
            DrawTextW(context, message.c_str(), -1, &client,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
        const auto before_blit = paint_now();
        if (context != window_context)
            copied = BitBlt(window_context, 0, 0, client_w, client_h, context, 0, 0, SRCCOPY) && copied;
        const auto before_end = paint_now();
        EndPaint(window, &paint);
        const auto complete = paint_now();
        const auto previous_sequence = state.painted_sequence;
        const bool new_frame = painted && painted->sequence != previous_sequence;
        static const bool log_frames = std::getenv("PSPRECOMP_FRAME_GENERATION_STATS") != nullptr;
        if (copied && new_frame) {
            state.painted_sequence = painted->sequence;
            log_frame_cadence("present", "win32-paint");
            if (log_frames) {
                const auto count = painted->generated ? ++state.painted_midpoint : ++state.painted_real;
                if (count == 1 || count % 60 == 0)
                    std::cerr << "[frame-generation-present] " << (painted->generated ? "midpoint=" : "real=")
                              << count << '\n';
            }
        }
        if (trace_paint && (new_frame || complete - paint_entry >= std::chrono::milliseconds(25))) {
            const auto us = [](Clock::duration duration) {
                return static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(duration).count());
            };
            std::fprintf(stderr,
                "[win32-paint-timing] timestamp_us=%lld seq=%llu previous_seq=%llu copied=%u generated=%u "
                "frame_age_us=%lld begin_us=%lld lock_us=%lld stretch_us=%lld blit_us=%lld end_us=%lld total_us=%lld\n",
                us(complete.time_since_epoch()), static_cast<unsigned long long>(painted ? painted->sequence : 0u),
                static_cast<unsigned long long>(previous_sequence), static_cast<unsigned>(copied),
                static_cast<unsigned>(painted && painted->generated), painted ? us(complete - painted->published_at) : -1LL,
                us(paint_begin - paint_entry), us(after_lock - before_lock), us(draw_end - draw_start),
                us(before_end - before_blit), us(complete - before_end), us(complete - paint_entry));
        }
        return 0;
    }
    case WM_CLOSE:
        state.close_requested.store(true, std::memory_order_relaxed);
        {
            const std::lock_guard guard(state.mutex);
            cancel_interpolated_frame(state);
            state.pause_signal.notify_one();
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

void window_thread_main(std::stop_token stop) {
    WindowState &state = window_state();
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = window_procedure;
    window_class.hInstance = instance;
    // The project does not define UNICODE, so IDC_ARROW expands to the ANSI
    // MAKEINTRESOURCE form; select the wide one explicitly.
    window_class.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    window_class.lpszClassName = L"VCSNativeDisplay";
    RegisterClassExW(&window_class);
    WNDCLASSEXW pause_class = window_class;
    pause_class.lpfnWndProc = pause_surface_procedure;
    pause_class.lpszClassName = L"VCSNativePauseSurface";
    RegisterClassExW(&pause_class);

    resolve_client_size(state);
    const DWORD style = state.configuration.fullscreen ? WS_POPUP : WS_OVERLAPPEDWINDOW;
    RECT bounds{0, 0, state.client_width, state.client_height};
    int window_x = 0;
    int window_y = 0;
    if (!state.configuration.fullscreen) {
        AdjustWindowRect(&bounds, style, FALSE);
        // Desktop resolution mode asks for a client as large as the monitor, and
        // the frame AdjustWindowRect adds on top of it made the window larger
        // than the screen. Placed at CW_USEDEFAULT it was also offset, so the
        // right and bottom of the client sat outside the monitor: the radar was
        // halved and the money/weapon icons were clipped by the screen edge, not
        // by the renderer. Fit the whole window inside the work area instead and
        // shrink the client by whatever the frame costs.
        RECT work{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const int frame_width = (bounds.right - bounds.left) - state.client_width;
        const int frame_height = (bounds.bottom - bounds.top) - state.client_height;
        const int available_width =
            static_cast<int>(std::max(1L, work.right - work.left)) - frame_width;
        const int available_height =
            static_cast<int>(std::max(1L, work.bottom - work.top)) - frame_height;
        state.client_width = std::clamp(state.client_width, 1, std::max(1, available_width));
        state.client_height = std::clamp(state.client_height, 1, std::max(1, available_height));
        bounds = RECT{0, 0, state.client_width, state.client_height};
        AdjustWindowRect(&bounds, style, FALSE);
        window_x = static_cast<int>(work.left);
        window_y = static_cast<int>(work.top);
    }
    const bool scripted_input = use_scripted_input();
    const HWND window = CreateWindowExW(
        scripted_input ? WS_EX_NOACTIVATE : 0, window_class.lpszClassName, L"VCSNative — GTA: Vice City Stories",
        style, window_x, window_y,
        bounds.right - bounds.left, bounds.bottom - bounds.top,
        nullptr, nullptr, instance, nullptr);
    if (window) {
        state.frame_ready_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        state.frame_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                    TIMER_MODIFY_STATE | SYNCHRONIZE);
        if (!state.frame_timer) state.frame_timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }
    state.window.store(window, std::memory_order_release);
    {
        std::lock_guard<std::mutex> guard(state.mutex);
        state.ready.store(true, std::memory_order_release);
    }
    state.ready_signal.notify_all();
    if (window == nullptr) return;

    ShowWindow(window, scripted_input ? SW_SHOWNOACTIVATE : SW_SHOW);
    UpdateWindow(window);
    if (!scripted_input) {
        SetForegroundWindow(window);
        state.focused.store(true, std::memory_order_relaxed);
    }
    SetTimer(window, kStatusTimer, 250u, nullptr);
    SetTimer(window, kPausePadTimer, 30u, nullptr);

    // Raw mouse input for the camera. Registered on this window rather than
    // with RIDEV_INPUTSINK, so the game stops turning when you tab away.
    if (!scripted_input) {
        const RAWINPUTDEVICE mouse{0x01u, 0x02u, 0u, window};
        RegisterRawInputDevices(&mouse, 1u, sizeof(mouse));
    }

    HANDLE wake_handles[2]{};
    DWORD handles = 0u;
    if (state.frame_timer) wake_handles[handles++] = state.frame_timer;
    const DWORD frame_ready_index = handles;
    if (state.frame_ready_event) wake_handles[handles++] = state.frame_ready_event;
    // WM_CLOSE only asks the guest to stop. Keep the HWND alive until the
    // renderer releases its swap chain, then wake the owner to destroy it.
    std::stop_callback wake(stop, [window] { PostMessageW(window, WM_NULL, 0, 0); });
    while (!stop.stop_requested()) {
        const DWORD event = MsgWaitForMultipleObjectsEx(handles, wake_handles, INFINITE,
                                                         QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (event == WAIT_FAILED || stop.stop_requested()) break;
        if (state.frame_timer && event == WAIT_OBJECT_0) {
            std::lock_guard lock(state.mutex);
            // An earlier timer can signal while the game submits a newer pair.
            if (state.pending_real_frame && std::chrono::steady_clock::now() >= state.real_due) {
                number_published_frame(state, *state.pending_real_frame);
                state.frame = std::move(state.pending_real_frame);
                InvalidateRect(window, nullptr, FALSE);
            }
            continue;
        }
        if (state.frame_ready_event && event == WAIT_OBJECT_0 + frame_ready_index) {
            window_procedure(window, kMessageFrameReady, 0, 0);
        }
        MSG message{};
        if (!PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) continue;
        if (message.message == WM_QUIT) break;
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    state.window.store(nullptr, std::memory_order_release);
    state.ready.store(false, std::memory_order_release);
    KillTimer(window, kStatusTimer);
    KillTimer(window, kPausePadTimer);
    DestroyWindow(window);
    if (state.back_buffer_dc) {
        SelectObject(state.back_buffer_dc, state.back_buffer_previous);
        DeleteObject(state.back_buffer_bitmap);
        DeleteDC(state.back_buffer_dc);
        state.back_buffer_dc = nullptr;
    }
    {
        std::lock_guard lock(state.frame_event_mutex);
        if (state.frame_ready_event) CloseHandle(state.frame_ready_event);
        state.frame_ready_event = nullptr;
    }
    {
        std::lock_guard lock(state.mutex);
        cancel_interpolated_frame(state);
        if (state.frame_timer) CloseHandle(state.frame_timer);
        state.frame_timer = nullptr;
    }
}

void ensure_window_started() {
    WindowState &state = window_state();
    static std::once_flag once;
    std::call_once(once, [&state] {
        state.configuration = vcs_configuration().display;
        state.thread = std::jthread(window_thread_main);
        std::unique_lock<std::mutex> guard(state.mutex);
        state.ready_signal.wait(guard, [&state] { return state.ready.load(std::memory_order_acquire); });
    });
}

void set_dx12_pause_visible(WindowState &state, HWND window, bool visible) {
    ge_gpu_backend_set_native_window(visible ? nullptr : window);
    state.dx12_pause_visible.store(visible);
}

} // namespace

bool display_window_enabled() {
    static const bool enabled = [] {
        const char *text = std::getenv("PSPRECOMP_WINDOW");
        if (text != nullptr && *text != '\0') return std::string(text) != "0";
        const VcsConfiguration &configuration = vcs_configuration();
        return configuration.initialized && configuration.display.enabled;
    }();
    return enabled;
}

bool display_window_graphics_panel(const ApplyPauseSettings &apply, GuestPauseView guest) {
    const auto backend = vcs_configuration().rendering.backend;
    auto &state = window_state();
    const bool native_dx12 = ge_gpu_backend_active() &&
        ((backend == RenderingBackend::DirectX12 && vcs_configuration().rendering.dx12_ge_color) ||
         (backend == RenderingBackend::Vulkan &&
          (ge_gpu_backend_presents_directly() || state.dx12_pause_visible.load())));
    if (!display_window_enabled() || (backend != RenderingBackend::Vulkan && !native_dx12)) return false;
    const HWND window = state.window.load();
    if (!window) return false;
    state.pause_enabled.store(true);
    if (state.guest_pause_active.load()) {
        using Phase = WindowState::GuestPausePhase;
        auto &phase = state.guest_pause_phase;
        auto &ticks = state.guest_pause_steps;
        const auto pulse = [&](std::uint32_t button, unsigned duration = 4u) {
            state.guest_pause_button.store(button);
            state.guest_pause_pulse_ticks = duration;
        };
        if (state.guest_pause_pulse_ticks && --state.guest_pause_pulse_ticks == 0)
            state.guest_pause_button.store(0);
        if (state.guest_pause_back.exchange(false)) {
            phase = Phase::Closing;
            ticks = 0;
            state.guest_pause_panel.store(-1);
            state.guest_pause_button.store(0);
            state.guest_pause_pulse_ticks = 0;
        }
        const auto target = state.guest_pause_tab.load();
        const bool legacy = target == kLegacyPausePage;
        const bool guest_closed = !guest.open && !guest.map_drawn && guest.tab != 10u &&
            (!legacy || !guest.frontend_active);
        if (target != 2u) {
            // Map interaction may change the guest tab while the radar is
            // still drawing. The radar hook identifies an actual map frame.
            const bool correct_page = legacy ? !guest_closed : target == 0u ? guest.map_drawn : guest.tab == target;
            const std::lock_guard guard(state.mutex);
            if (phase != Phase::Closing && correct_page && guest.content_ready && state.frame) {
                if (!state.guest_content && target == 0u)
                    runtime_log_line("[pause-pc] native map content ready");
                state.guest_content = state.frame;
                if (target == 0u) state.pause_map.guest = guest.map;
                PostMessageW(window, kMessagePresent, 0, 0);
            }
        }
        switch (phase) {
        case Phase::Opening:
            if (guest.open) {
                if (legacy && !state.guest_legacy_start_tab) {
                    phase = Phase::Viewing;
                    state.guest_pause_panel.store(kLegacyPausePage);
                    runtime_log_line("[pause-pc] opened original menus");
                } else {
                    phase = Phase::Selecting;
                    ticks = 8;
                }
            } else if (ticks == 3u || ticks == 33u) {
                // Let the guest observe release of the Start pulse used to
                // close the previous original page before opening another one.
                pulse(kPspStart);
            }
            break;
        case Phase::Selecting:
            if (guest.open && guest.tab == state.guest_legacy_start_tab.value_or(target)) {
                phase = Phase::Viewing;
                ticks = 0;
                state.guest_pause_panel.store(legacy ? kLegacyPausePage : static_cast<int>(guest.tab));
                PostMessageW(window, kMessagePresent, 0, 0);
                runtime_log_line(legacy ? "[pause-pc] opened original menus on tab " + std::to_string(guest.tab)
                                        : "[pause-pc] guest view tab=" + std::to_string(guest.tab));
            } else if (guest.open && ticks % 12 == 0) {
                const auto desired = state.guest_legacy_start_tab.value_or(target);
                if (legacy) {
                    runtime_log_line("[pause-pc] navigating original menus tab=" + std::to_string(guest.tab) +
                                     " destination=" + std::to_string(desired));
                }
                if (legacy && desired == 5u && guest.tab < 5u)
                    pulse(guest.tab == 0u ? kPspDown : kPspLeft);
                else if (legacy && desired == 4u && guest.tab >= 5u)
                    pulse(kPspUp);
                else
                    pulse(guest.tab < desired ? kPspRight : kPspLeft);
            }
            break;
        case Phase::Viewing:
            if (legacy) {
                if (guest_closed) {
                    state.guest_pause_return_menu.reset();
                    state.guest_pause_active.store(false);
                    state.guest_pause_panel.store(-1);
                    state.guest_pause_button.store(0);
                    if (native_dx12) set_dx12_pause_visible(state, window, false);
                    PostMessageW(window, kMessagePresent, 0, 0);
                    runtime_log_line("[pause-pc] closed original menus");
                    return false;
                }
            } else if (target == 2u) {
                if (guest.tab == 10u) {
                    // Selection and confirmation are separate pages in ULES-00502.
                    // The player already confirmed in the native pause.
                    phase = Phase::ConfirmingLoad;
                    ticks = 0;
                } else if (guest.tab == 2u && (ticks == 8 || ticks == 32)) {
                    pulse(kPspCross);
                } else if (ticks > 150u) {
                    phase = Phase::Closing;
                    ticks = 0;
                }
            } else if (target == 0u) {
                state.missed_map_draws = guest.map_drawn ? 0u : state.missed_map_draws + 1u;
                if (state.missed_map_draws > 30u && guest.tab != target) {
                    runtime_log_line("[pause-pc] map draw stopped; guest tab=" + std::to_string(guest.tab));
                    state.guest_pause_panel.store(-1);
                    state.guest_pause_button.store(0);
                    phase = Phase::Closing;
                    ticks = 0;
                    break;
                }
                if (state.guest_pause_pulse_ticks == 0) {
                    if (state.map_waypoint_requested.exchange(false)) {
                        pulse(kPspSquare, 8u);
                    }
                }
            } else if (guest.tab != target) {
                state.guest_pause_panel.store(-1);
                state.guest_pause_button.store(0);
                phase = Phase::Closing;
                ticks = 0;
            }
            break;
        case Phase::ConfirmingLoad:
            if (guest.tab != 10u) {
                if (guest.open) {
                    phase = Phase::Closing;
                    ticks = 0;
                    break;
                }
                state.guest_pause_active.store(false);
                state.guest_pause_button.store(0);
                state.guest_pause_panel.store(-1);
                if (native_dx12) set_dx12_pause_visible(state, window, false);
                PostMessageW(window, kMessagePresent, 0, 0);
                runtime_log_line("[pause-pc] confirmed load; guest tab=" + std::to_string(guest.tab));
                return false;
            }
            if (ticks == 8) pulse(kPspDown);
            if (ticks == 24) pulse(kPspCross);
            break;
        case Phase::Closing:
            if ((guest.tab == 10u || (legacy && guest.frontend_active && guest.tab >= 8u)) && ticks % 12 == 0)
                pulse(kPspCircle);
            else if ((guest.tab < 8u || guest.map_drawn) && ticks % 12 == 0) pulse(kPspStart);
            break;
        }
        ++ticks;
        const bool timed_out = phase != Phase::Viewing && ticks > 150u;
        // The EU frontend can leave its last tab number latched on exit.
        // Wait for the open flag and radar draw to clear after the close pulse.
        if (timed_out && !guest_closed && phase != Phase::Closing) {
            phase = Phase::Closing;
            ticks = 0;
            state.guest_pause_panel.store(-1);
        }
        if (!guest.available || (guest_closed && ((phase == Phase::Closing && ticks >= 4u) || timed_out))) {
            state.guest_pause_button.store(0);
            state.guest_pause_panel.store(-1);
            state.pause_requested.store(true);
        } else {
            return false;
        }
    }
    if (!state.pause_requested.exchange(false)) return false;

    // A DXGI flip swapchain and GDI cannot paint the same window together.
    if (native_dx12) set_dx12_pause_visible(state, window, true);
    audio_output_pause(true);
    runtime_log_line("[pause-pc] opened");
    std::unique_lock lock(state.mutex);
    cancel_interpolated_frame(state);
    state.pause_action = PauseAction::None;
    auto pause_settings = graphics_settings_from(vcs_configuration());
    pause_settings.legacy = guest.legacy;
    const auto gpu_report = ge_gpu_backend_report();
    pause_settings.dlss_available = gpu_report.dlss_available;
    pause_settings.frame_generation_available = gpu_report.frame_generation_available;
    pause_settings.dlss_fg_supported = gpu_report.dlss_fg_supported;
    pause_settings.dlss_fg_support_code = gpu_report.dlss_fg_support_code;
    pause_settings.fsr_temporal_available = gpu_report.fsr_temporal_available;
    if (state.guest_pause_return_menu) {
        state.pause_menu = std::move(state.guest_pause_return_menu);
        state.guest_pause_return_menu.reset();
        state.pause_menu->refresh_legacy_settings(pause_settings.legacy);
    } else {
        state.pause_menu.emplace(std::move(pause_settings));
    }
    state.guest_content.reset();
    state.guest_pause_active.store(false);
    PostMessageW(window, kMessagePresent, 0, 0);
    while (!state.close_requested.load()) {
        state.pause_signal.wait(lock, [&] {
            return state.close_requested.load() || state.pause_action != PauseAction::None;
        });
        const auto action = state.pause_action;
        if (state.close_requested.load() || action == PauseAction::Resume || action == PauseAction::Quit) {
            if (action == PauseAction::Quit) state.close_requested.store(true);
            break;
        }
        if (action == PauseAction::Map || action == PauseAction::Statistics || action == PauseAction::Load ||
            action == PauseAction::Legacy || action == PauseAction::LegacyControls || action == PauseAction::LegacyAudio) {
            if (guest.available) {
                switch (action) {
                case PauseAction::Map: state.guest_pause_tab = 0u; break;
                case PauseAction::Load: state.guest_pause_tab = 2u; break;
                case PauseAction::Statistics: state.guest_pause_tab = 3u; break;
                default: state.guest_pause_tab = kLegacyPausePage; break;
                }
                state.guest_legacy_start_tab.reset();
                if (action == PauseAction::LegacyControls || action == PauseAction::LegacyAudio) {
                    // ULES-00502's Config and Audio tabs follow Map, Brief, Game and Stats.
                    state.guest_legacy_start_tab = action == PauseAction::LegacyControls ? 4u : 5u;
                    state.guest_pause_return_menu = std::move(state.pause_menu);
                }
                state.guest_pause_phase = WindowState::GuestPausePhase::Opening;
                state.guest_pause_steps = 0;
                state.guest_pause_pulse_ticks = 0;
                state.blocked_legacy_buttons = UINT32_MAX;
                state.missed_map_draws = 0;
                state.guest_pause_back.store(false);
                state.map_waypoint_requested.store(false);
                state.map_zoom_requested.store(0);
                state.map_pan_keys.store(0);
                state.map_filter.store(PauseMapFilter::None);
                state.pause_map = {};
                state.guest_content.reset();
                state.guest_pause_active.store(true);
                break;
            }
            state.pause_menu->status = L"Esta página não está disponível neste momento.";
        }
        if (action == PauseAction::Apply) {
            const auto draft = state.pause_menu->draft;
            const bool host_changed = state.pause_menu->host_settings_changed();
            state.pause_menu->status = L"Aplicando alterações…";
            PostMessageW(window, kMessagePresent, 0, 0);
            lock.unlock();
            const auto started = std::chrono::steady_clock::now();
            std::string error;
            const bool applied = apply(draft, host_changed, error);
            if (native_dx12) set_dx12_pause_visible(state, window, true);
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started);
            runtime_log_line("[pause-pc] apply " + std::to_string(elapsed.count()) + " ms");
            lock.lock();
            if (applied) {
                const bool resize = state.configuration.fullscreen != draft.fullscreen ||
                    state.configuration.resolution_mode != draft.resolution_mode;
                state.configuration = vcs_configuration().display;
                if (resize) PostMessageW(window, kMessageResizeForSettings, 0, 0);
                state.pause_menu->mark_applied(draft);
                state.pause_menu->status = L"Alterações aplicadas.";
            } else {
                state.pause_menu->status = L"Falha ao aplicar. Tente novamente.";
            }
        }
        state.pause_action = PauseAction::None;
        PostMessageW(window, kMessagePresent, 0, 0);
    }
    state.pause_menu.reset();
    state.pause_action = PauseAction::None;
    state.mouse_dx.store(0);
    state.mouse_dy.store(0);
    state.wheel.store(0);
    lock.unlock();
    if (native_dx12 && !state.close_requested.load())
        set_dx12_pause_visible(state, window, state.guest_pause_active.load());
    audio_output_pause(false);
    PostMessageW(window, kMessagePresent, 0, 0);
    runtime_log_line("[pause-pc] closed");
    return true;
}

bool display_window_save_dialog_available() {
    return window_state().window.load() != nullptr;
}

std::optional<std::size_t> display_window_choose_save_slot(
    std::span<const std::wstring> labels, bool saving, unsigned preferred) {
    auto &state = window_state();
    const HWND window = state.window.load();
    if (!window || state.close_requested.load()) return std::nullopt;
    const auto backend = vcs_configuration().rendering.backend;
    const bool native_dx12 = ge_gpu_backend_active() &&
        ((backend == RenderingBackend::DirectX12 && vcs_configuration().rendering.dx12_ge_color) ||
         (backend == RenderingBackend::Vulkan &&
          (ge_gpu_backend_presents_directly() || state.dx12_pause_visible.load())));
    if (native_dx12) set_dx12_pause_visible(state, window, true);
    runtime_log_line(saving ? "[savedata-pc] save slot picker opened" : "[savedata-pc] load slot picker opened");
    audio_output_pause(true);
    std::unique_lock lock(state.mutex);
    state.save_slots.emplace(WindowsSaveSlots{labels, saving, preferred});
    PostMessageW(window, kMessagePresent, 0, 0);
    state.pause_signal.wait(lock, [&] {
        return state.close_requested.load() || state.save_slots->result != -2;
    });
    const int result = state.save_slots->result;
    state.save_slots.reset();
    if (!saving && state.guest_pause_active.load() && state.guest_pause_tab == 2u) {
        if (result < 0) {
            state.guest_pause_back.store(true);
        } else {
            state.guest_pause_active.store(false);
            state.guest_pause_button.store(0);
            state.guest_pause_panel.store(-1);
        }
    }
    lock.unlock();
    if (native_dx12 && !state.guest_pause_active.load() && !state.close_requested.load())
        set_dx12_pause_visible(state, window, false);
    audio_output_pause(false);
    PostMessageW(window, kMessagePresent, 0, 0);
    if (result < 0) return std::nullopt;
    return static_cast<std::size_t>(result);
}

void display_window_start() {
    if (!display_window_enabled()) return;
    ensure_window_started();
    if (vcs_configuration().rendering.backend != RenderingBackend::DirectX12 &&
        vcs_configuration().rendering.backend != RenderingBackend::Vulkan) return;

    WindowState &state = window_state();
    HWND window = state.window.load(std::memory_order_acquire);
    if (ge_gpu_backend_active()) {
        // Native GE owns the swapchain. Avoid creating a second
        // presenter/device for the same HWND.
        ge_gpu_backend_set_native_window(window);
        return;
    }
    if (vcs_configuration().rendering.backend != RenderingBackend::DirectX12) return;

    // Native GE may have been intentionally disabled or may have failed its
    // feature probe. In non-strict play mode the stable software GE can still
    // be shown through the standalone D3D12 presenter.
    std::string error;
    if (window == nullptr || !dx12_presenter_initialize(window, error)) {
        runtime_log_error("dx12 initialize", error.empty() ? "window unavailable" : error);
        std::cerr << "[dx12] initialize failed at startup: "
                  << (error.empty() ? "window unavailable" : error) << "\n";
        return;
    }
    const Dx12PresenterStatus dx = dx12_presenter_status();
    std::cout << "DirectX 12 presenter:  " << dx.adapter_name
              << " / " << dx.frames_in_flight << " frames in flight"
              << (dx.tearing_supported ? " / tearing" : "") << "\n";
}

void display_window_set_aspect_lock(bool locked) noexcept {
    if (!display_window_enabled()) return;
    window_state().aspect_lock.store(locked, std::memory_order_relaxed);
}

void display_window_set_status(const char *status) {
    if (!display_window_enabled() || status == nullptr) return;
    WindowState &state = window_state();
    if (!state.ready.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> guard(state.mutex);
    state.status = status;
}

void display_window_present(const psprecomp::GuestMemory &memory,
                            const FramebufferDescription &description) {
    if (!display_window_enabled()) return;
    ensure_window_started();
    if (description.address == 0u || description.width == 0u || description.height == 0u ||
        description.stride == 0u) {
        return;
    }
    WindowState &state = window_state();
    const HWND window = state.window.load(std::memory_order_acquire);
    if (window == nullptr) return;

    if (vcs_configuration().rendering.backend == RenderingBackend::DirectX12 &&
        !vcs_configuration().rendering.dx12_ge_color) {
        if (!dx12_presenter_active()) {
            std::string error;
            if (!dx12_presenter_initialize(window, error)) {
                runtime_log_error("dx12 initialize", error);
                std::cerr << "[dx12] initialize failed: " << error << "\n";
            }
        }
        if (dx12_presenter_active()) {
            try {
                std::vector<std::byte> rgba = decode_framebuffer_rgba(memory, description);
                std::string error;
                if (!dx12_presenter_present_rgba(
                        rgba, description.width, description.height, state.configuration,
                        state.aspect_lock.load(std::memory_order_relaxed), error)) {
                    runtime_log_error("dx12 present", error);
                    std::cerr << "[dx12] present failed: " << error << "\n";
                    dx12_presenter_shutdown();
                } else {
                    return;
                }
            } catch (const std::exception &error) {
                runtime_log_error("dx12 framebuffer decode", error.what());
                std::cerr << "[dx12] framebuffer decode failed: " << error.what() << "\n";
                return;
            }
        }
    }

    std::vector<std::uint8_t> rgb;
    try {
        rgb = decode_framebuffer_rgb(memory, description);
    } catch (const std::exception &) {
        // A transient framebuffer pointer outside EDRAM must never take the
        // host down; the previous frame simply stays on screen.
        return;
    }

    auto &frame = staging_frame(description.width, description.height);
    for (std::size_t index = 0; index < frame->pixels.size(); ++index) {
        const std::uint32_t red = rgb[index * 3u + 0u];
        const std::uint32_t green = rgb[index * 3u + 1u];
        const std::uint32_t blue = rgb[index * 3u + 2u];
        frame->pixels[index] = (red << 16u) | (green << 8u) | blue;
    }
    publish_frame(state, window, frame);
}

void display_window_present_rgba(std::span<const std::byte> rgba,
                                 std::uint32_t width,
                                 std::uint32_t height,
                                 std::span<const std::byte> midpoint) {
    if (!display_window_enabled() || width == 0u || height == 0u) return;
    const std::size_t pixel_count = static_cast<std::size_t>(width) * height;
    if (rgba.size() < pixel_count * 4u) return;
    const bool trace_publish = window_publish_diagnostics();
    PublishTiming timing;
    if (trace_publish) timing.entry = PublishTiming::Clock::now();
    ensure_window_started();
    WindowState &state = window_state();
    const HWND window = state.window.load(std::memory_order_acquire);
    if (window == nullptr) return;
    if (vcs_configuration().rendering.backend == RenderingBackend::DirectX12 &&
        !vcs_configuration().rendering.dx12_ge_color) {
        if (!dx12_presenter_active()) {
            std::string error;
            if (!dx12_presenter_initialize(window, error)) {
                runtime_log_error("dx12 initialize", error);
                std::cerr << "[dx12] initialize failed: " << error << "\n";
            }
        }
        if (dx12_presenter_active()) {
            std::string error;
            if (!dx12_presenter_present_rgba(
                    rgba, width, height, state.configuration,
                    state.aspect_lock.load(std::memory_order_relaxed), error)) {
                runtime_log_error("dx12 present", error);
                std::cerr << "[dx12] present failed: " << error << "\n";
                dx12_presenter_shutdown();
            } else {
                return;
            }
        }
    }
    auto &frame = staging_frame(width, height);
    if (trace_publish) timing.pack_started = PublishTiming::Clock::now();
    const auto pack_rgba = [&](std::span<const std::byte> source, PresentedFrame &output) {
        std::size_t index = 0;
#if defined(__GNUC__) && defined(__x86_64__)
        static const bool use_avx2 = [] {
            const char *flag = std::getenv("PSPRECOMP_WIN32_AVX2_FRAME_PACK");
            return flag != nullptr && std::strcmp(flag, "1") == 0 && __builtin_cpu_supports("avx2");
        }();
        if (use_avx2) index = pack_rgba_avx2(source.data(), output.pixels.data(), pixel_count);
#endif
        for (; index < pixel_count; ++index) {
            std::uint32_t packed = 0u;
            std::memcpy(&packed, source.data() + index * 4u, sizeof(packed));
            output.pixels[index] = (packed & 0x0000FF00u) |
                                   ((packed & 0x000000FFu) << 16u) |
                                   ((packed >> 16u) & 0x000000FFu);
        }
    };
    pack_rgba(rgba, *frame);
    if (trace_publish) timing.pack_finished = PublishTiming::Clock::now();
    const auto now = std::chrono::steady_clock::now();
    const auto interval = now - state.last_present;
    state.last_present = now;
    if (midpoint.size() >= pixel_count * 4u && interval <= std::chrono::milliseconds(35)) {
        thread_local std::shared_ptr<PresentedFrame> generated;
        if (generated.use_count() != 1) generated = std::make_shared<PresentedFrame>();
        generated->width = width;
        generated->height = height;
        generated->pixels.resize(pixel_count);
        generated->generated = true;
        pack_rgba(midpoint, *generated);
        using TimerTicks = std::chrono::duration<LONGLONG, std::ratio<1, 10'000'000>>;
        const auto half = std::clamp(std::chrono::duration_cast<TimerTicks>(interval / 2),
                                     TimerTicks{30'000}, TimerTicks{330'000});
        const LARGE_INTEGER due{.QuadPart = -half.count()};
        const auto deadline = std::chrono::steady_clock::now() + half;
        bool scheduled = false;
        {
            std::lock_guard guard(state.mutex);
            if (state.frame_timer && !state.pending_real_frame && !state.pause_menu && !state.save_slots &&
                !state.guest_pause_active.load() && !state.close_requested.load() &&
                SetWaitableTimer(state.frame_timer, &due, 0, nullptr, nullptr, FALSE)) {
                state.real_due = deadline;
                state.pending_real_frame = frame;
                number_published_frame(state, *generated);
                state.frame.swap(generated);
                scheduled = true;
            }
        }
        if (scheduled) {
            request_frame_paint(state, window);
            return;
        }
    }
    publish_frame(state, window, frame, trace_publish ? &timing : nullptr);
}

DisplayWindowSurface display_window_surface() {
    if (!display_window_enabled()) return {};
    ensure_window_started();
    WindowState &state = window_state();
    HWND window = state.window.load(std::memory_order_acquire);
    if (window == nullptr) return {};
    RECT client{};
    GetClientRect(window, &client);
    return {window, GetModuleHandleW(nullptr),
            static_cast<std::uint32_t>(std::max(0L, client.right - client.left)),
            static_cast<std::uint32_t>(std::max(0L, client.bottom - client.top))};
}

std::uint32_t display_window_buttons() {
    // Shares one reading with the analog path. Doing its own pass over
    // kKeyBindings is what left the mouse out entirely: the mouse buttons and
    // the wheel live in the reading below, so punching and tuning the radio
    // never reached the guest while the keyboard worked fine.
    return display_window_input().buttons;
}

void display_window_analog(std::uint8_t &x, std::uint8_t &y) {
    const HostInputState input = display_window_input();
    x = input.analog_x;
    y = input.analog_y;
}

HostInputState display_window_input() {
    if (use_scripted_input()) return {};
    // The buttons and the analog stick are fetched by separate callers within
    // one controller poll, and the mouse deltas can only be drained once -- so
    // the reading is cached for a few milliseconds and both callers get the
    // same one. Shorter than a frame, so nothing here is ever perceptibly old.
    static std::mutex cache_mutex;
    static HostInputState cached{};
    static std::chrono::steady_clock::time_point cached_at{};
    const std::lock_guard<std::mutex> guard(cache_mutex);
    const auto now = std::chrono::steady_clock::now();
    if (cached_at.time_since_epoch().count() != 0 &&
        now - cached_at < std::chrono::milliseconds(4))
        return cached;
    cached_at = now;
    cached = HostInputState{};

    HostInputState input{};
    const auto publish = [&]() -> HostInputState & { cached = input; return cached; };
    if (!display_window_enabled()) return publish();
    WindowState &state = window_state();
    if (!state.ready.load(std::memory_order_acquire)) return publish();

    // The mouse keeps accumulating while the window is not focused, so the
    // deltas are drained either way. Leaving them to pile up made the camera
    // whip round on the frame focus came back.
    const std::int32_t mouse_dx = state.mouse_dx.exchange(0, std::memory_order_relaxed);
    const std::int32_t mouse_dy = state.mouse_dy.exchange(0, std::memory_order_relaxed);
    const std::int32_t wheel = state.wheel.exchange(0, std::memory_order_relaxed);
    if (state.guest_pause_active.load()) {
        input.buttons = state.guest_pause_button.load();
        const auto tab = state.guest_pause_panel.load();
        if (state.focused.load() && tab == kLegacyPausePage) {
            constexpr KeyBinding legacy_keys[]{
                {VK_UP, kPspUp}, {VK_DOWN, kPspDown}, {VK_LEFT, kPspLeft}, {VK_RIGHT, kPspRight},
                {VK_RETURN, kPspCross}, {VK_SPACE, kPspCross}, {VK_BACK, kPspCircle},
                {'Q', kPspLTrigger}, {'E', kPspRTrigger}, {'X', kPspSquare}, {'Y', kPspTriangle},
                {VK_TAB, kPspSelect}
            };
            std::uint32_t buttons = 0;
            for (const auto &binding : legacy_keys)
                if (key_down(binding.virtual_key)) buttons |= binding.psp_button;
            if (const auto read = xinput_get_state()) {
                XInputStatePacket pad{};
                if (read(0u, &pad) == 0u) {
                    buttons |= psp_pad_buttons(pad.gamepad.buttons);
                    input.analog_x = stick_to_psp(pad.gamepad.lx, false);
                    input.analog_y = stick_to_psp(pad.gamepad.ly, true);
                }
            }
            state.blocked_legacy_buttons &= buttons;
            input.buttons |= buttons & ~state.blocked_legacy_buttons;
        } else if (state.focused.load() && tab == 3) {
            if (key_down(VK_RETURN) || key_down(VK_SPACE)) input.buttons |= kPspCross;
            if (key_down(VK_UP)) input.buttons |= kPspUp;
            if (key_down(VK_DOWN)) input.buttons |= kPspDown;
            if (const auto read = xinput_get_state()) {
                XInputStatePacket pad{};
                if (read(0u, &pad) == 0u)
                    input.buttons |= psp_pad_buttons(pad.gamepad.buttons) & (kPspCross | kPspUp | kPspDown);
            }
        }
        return publish();
    }
    if (!state.focused.load(std::memory_order_relaxed)) return publish();

    for (const KeyBinding &binding : kKeyBindings)
        if ((binding.virtual_key != VK_ESCAPE || !state.pause_enabled.load() || state.aspect_lock.load()) &&
            key_down(binding.virtual_key)) input.buttons |= binding.psp_button;
    const bool driving = vcs_player_in_vehicle();
    if (key_down(VK_LBUTTON)) input.buttons |= kPspCircle;
    if (driving) {
        if (key_down(VK_SPACE) || key_down(VK_RCONTROL)) input.buttons |= kPspRTrigger;
        if (key_down('H') || key_down(VK_CAPITAL)) input.buttons |= kPspDown;
        if (key_down('R')) input.buttons |= kPspLeft;
        if (key_down('4')) input.buttons |= kPspRight;
    } else {
        if (key_down(VK_SPACE)) input.buttons |= kPspCross;
        if (key_down(VK_LSHIFT) || key_down(VK_RSHIFT) || key_down(VK_RCONTROL)) input.buttons |= kPspSquare;
        if (key_down('Q')) input.buttons |= kPspLeft;
        if (key_down('E')) input.buttons |= kPspRight;
        input.mouse_aim = key_down(VK_RBUTTON) || key_down(VK_CAPITAL);
        if (input.mouse_aim) input.buttons |= kPspRTrigger | kPspDown;
        if (key_down(VK_MBUTTON) || key_down('1') || key_down(VK_NUMPAD1)) input.buttons |= kPspLTrigger | kPspRTrigger;
    }

    int move_x = 0;
    int move_y = 0;
    if (key_down(kMoveLeft)) move_x -= 1;
    if (key_down(kMoveRight)) move_x += 1;
    if (!driving) {
        if (key_down(kMoveForward)) move_y -= 1;
        if (key_down(kMoveBack)) move_y += 1;
    } else {
        // In a vehicle the stick's Y axis is lean, not throttle, so W and S
        // must keep out of it -- feeding it made the bike wheelie every time
        // the player accelerated. San Andreas leans with the arrow keys, and
        // that is where it goes.
        if (key_down(VK_UP)) move_y -= 1;
        if (key_down(VK_DOWN)) move_y += 1;
    }
    // W and S drive whatever the context: the accessors they reach are the
    // vehicle's own, so on foot the guest never asks and nothing happens.
    input.accelerate = key_down(kMoveForward);
    input.brake = key_down(kMoveBack);
    // Left Alt is San Andreas' walk modifier: half deflection instead of full.
    const int reach = key_down(VK_LMENU) ? 60 : 127;
    input.analog_x = static_cast<std::uint8_t>(std::clamp(128 + move_x * reach, 0, 255));
    input.analog_y = static_cast<std::uint8_t>(std::clamp(128 + move_y * reach, 0, 255));

    // San Andreas puts weapon cycling and radio tuning on the same wheel, and
    // VCS puts both on the D-pad -- so one binding reproduces both, without the
    // host needing to know whether you are on foot or driving.
    //
    // Held across several polls rather than pulsed for one. A wheel notch is
    // instantaneous, and a button that goes down and up inside a single poll is
    // a press the game never sees: it compares this poll against the last one
    // to find edges, and both of them can miss the middle.
    static int wheel_hold = 0;
    static std::uint32_t wheel_button = 0u;
    if (wheel != 0) {
        wheel_button = wheel > 0 ? kPspLeft : kPspRight;
        wheel_hold = 4;
    }
    if (wheel_hold > 0) {
        --wheel_hold;
        input.buttons |= wheel_button;
    }

    const ControlsConfiguration &controls = vcs_configuration().controls;
    input.camera_x = vcs_mouse_camera_axis(mouse_dx);
    if (driving && input.camera_x == 0)
        input.camera_x = 100 * (int(key_down('E')) - int(key_down('Q')));
    // Negated: raw mouse Y grows downwards, and the axis the game reads treats
    // positive as looking up. Pushing the mouse forward has to raise the view.
    input.camera_y = vcs_mouse_camera_axis(mouse_dy) * (controls.invert_camera_y ? 1 : -1);
    static const bool input_diag = std::getenv("PSPRECOMP_CAMERA_DIAG") != nullptr;
    if (input_diag && (input.camera_x || input.camera_y || input.accelerate || input.brake ||
                       (input.buttons & (kPspCross | kPspSquare | kPspRTrigger)))) {
        static unsigned samples = 0u;
        if ((samples++ % 30u) == 0u) {
            std::fprintf(stderr, "[pc-input] vehicle=%d buttons=%04x stick=%u,%u mouse=%d,%d\n", driving,
                         input.buttons, input.analog_x, input.analog_y, input.camera_x, input.camera_y);
        }
    }

    if (const PfnXInputGetState get_state = xinput_get_state()) {
        XInputStatePacket pad{};
        if (get_state(0u, &pad) == 0u) {
            const std::uint16_t b = pad.gamepad.buttons;
            // The pad follows San Andreas' console layout, which is also the
            // scheme ThirteenAG's plugin assumes: cross accelerates and
            // sprints, square brakes and jumps, triangle enters vehicles.
            input.buttons |= psp_pad_buttons(b);
            if ((b & kPadStart) && (!state.pause_enabled.load() || state.aspect_lock.load()))
                input.buttons |= kPspStart;
            // Modern on-foot layout: LT aims (PSP R), RT fires (PSP Circle).
            // Keep shoulder/face buttons as aliases. In vehicles, triggers
            // only drive: sending PSP R as well would suppress the throttle.
            if (!driving) {
                if (pad.gamepad.left_trigger > 64u) input.buttons |= kPspRTrigger;
                if (pad.gamepad.right_trigger > 64u) input.buttons |= kPspCircle;
            }
            // Vehicle accessors read these flags independently of the game's
            // ModernControlScheme setting.
            if (pad.gamepad.right_trigger > 64u) input.accelerate = true;
            if (pad.gamepad.left_trigger > 64u) input.brake = true;

            const std::uint8_t pad_x = stick_to_psp(pad.gamepad.lx, false);
            // PSP Y grows downwards, the stick's grows upwards.
            const std::uint8_t pad_y = stick_to_psp(pad.gamepad.ly, true);
            if (pad_x != 128u || pad_y != 128u) {
                input.analog_x = pad_x;
                input.analog_y = pad_y;
            }
            // Not inverted, unlike the left stick: the camera axis reads
            // positive as up, which is the direction the stick already gives.
            const int camera_x = stick_to_psp(pad.gamepad.rx, false) - 128;
            int camera_y = stick_to_psp(pad.gamepad.ry, false) - 128;
            if (controls.invert_camera_y) camera_y = -camera_y;
            if (camera_x != 0 || camera_y != 0) {
                input.camera_x = std::clamp(camera_x, -127, 127);
                input.camera_y = std::clamp(camera_y, -127, 127);
            }
        }
    }
    return publish();
}

bool display_window_close_requested() {
    if (!display_window_enabled()) return false;
    return window_state().close_requested.load(std::memory_order_relaxed);
}

bool display_window_native_map_active() {
    if (!display_window_enabled()) return false;
    // Guest-thread query. Suppress the PSP overlays from the first map draw,
    // before Windows begins presenting that tab.
    const auto &state = window_state();
    return state.guest_pause_active.load() && state.guest_pause_tab == 0u;
}

PauseMapFilter display_window_take_map_filter() {
    return window_state().map_filter.exchange(PauseMapFilter::None);
}

PauseMapMotion display_window_take_map_motion() {
    auto &state = window_state();
    if (state.guest_pause_panel.load() != 0) return {};
    const auto keys = state.map_pan_keys.load();
    const auto held = [&](WPARAM key) { return float((keys & map_pan_key(key)) != 0); };
    PauseMapMotion motion{held(VK_RIGHT) - held(VK_LEFT), held(VK_DOWN) - held(VK_UP),
                          state.map_zoom_requested.exchange(0)};
    if (motion.x != 0 || motion.y != 0 || !state.focused.load()) return motion;
    if (const auto read = xinput_get_state()) {
        XInputStatePacket pad{};
        if (read(0u, &pad) == 0u) {
            motion.x = (stick_to_psp(pad.gamepad.lx, false) - 128) / 127.0f;
            motion.y = (stick_to_psp(pad.gamepad.ly, true) - 128) / 127.0f;
        }
    }
    return motion;
}

static void stop_window_thread(WindowState &state) {
    dx12_presenter_shutdown();
    if (state.thread.joinable()) {
        state.thread.request_stop();
        state.thread.join();
    }
}

Win32DisplayLifetime::~Win32DisplayLifetime() {
    auto &state = window_state();
    if (!state.thread.joinable()) return;
    // A startup error or exception bypassed the normal shutdown sequence.
    if ((vcs_configuration().rendering.backend == RenderingBackend::DirectX12 ||
         vcs_configuration().rendering.backend == RenderingBackend::Vulkan) &&
        ge_gpu_backend_active()) shutdown_ge_gpu_backend_for_exit();
    stop_window_thread(state);
}

// Keeps the last rendered frame on screen after the guest stops so the run can
// be inspected.  PSPRECOMP_WINDOW_HOLD=0 closes immediately instead.
void display_window_shutdown() {
    if (!display_window_enabled()) {
        dx12_presenter_shutdown();
        return;
    }
    WindowState &state = window_state();
    const HWND window = state.window.load(std::memory_order_acquire);
    const char *hold = std::getenv("PSPRECOMP_WINDOW_HOLD");
    if (window && (!hold || std::string_view(hold) != "0")) {
        SetWindowTextW(window, L"VCSNative — stopped (close this window)");
        while (!state.close_requested.load(std::memory_order_relaxed) &&
               state.window.load(std::memory_order_acquire) != nullptr) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    stop_window_thread(state);
}

} // namespace vcs

#else

namespace vcs {

bool display_window_enabled() { return false; }
void display_window_start() {}
void display_window_set_status(const char *) {}
void display_window_set_aspect_lock(bool) noexcept {}
void display_window_present(const psprecomp::GuestMemory &, const FramebufferDescription &) {}
void display_window_present_rgba(std::span<const std::byte>, std::uint32_t, std::uint32_t,
                                 std::span<const std::byte>) {}
DisplayWindowSurface display_window_surface() { return {}; }
std::uint32_t display_window_buttons() { return 0u; }
void display_window_analog(std::uint8_t &x, std::uint8_t &y) { x = 128u; y = 128u; }
HostInputState display_window_input() { return {}; }
bool display_window_close_requested() { return false; }
void display_window_shutdown() {}

} // namespace vcs

#endif
