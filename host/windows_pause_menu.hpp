#pragma once

#include "graphics_settings.hpp"

#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace vcs {

enum class PauseAction { None, Resume, Apply, Map, Statistics, Quit, Load, Legacy, LegacyControls, LegacyAudio };
enum class MapAction { None, Waypoint, Extras, Empire, ZoomIn, ZoomOut };

void draw_pause_background(HDC dc, int width, int height, const wchar_t *title, const wchar_t *help);

class WindowsPauseMap {
public:
    void draw(HDC dc, int width, int height) const;
    [[nodiscard]] RECT viewport(int width, int height) const;
    [[nodiscard]] RECT guest_frame(int width, int height) const;
    MapAction key(WPARAM key);
    MapAction click(int x, int y, int width, int height);

    GuestMapView guest;

private:
    bool show_legend{true};
    int legend_page{};
};

struct WindowsSaveSlots {
    std::span<const std::wstring> labels;
    bool saving{};
    unsigned selected{};
    int result{-2};
    bool confirming{};

    void draw(HDC dc, int width, int height) const;
    void key(WPARAM key);
    void pointer(int x, int y, int width, int height, bool click);
};

class WindowsPauseMenu {
public:
    explicit WindowsPauseMenu(GraphicsSettings settings) : draft(settings), applied(settings) {}

    void draw(HDC context, int width, int height) const;
    PauseAction key(WPARAM key);
    PauseAction pointer(int x, int y, int width, int height, bool click);
    void scroll(int steps);
    [[nodiscard]] bool host_settings_changed() const {
        auto previous = applied;
        previous.legacy = draft.legacy;
        return previous != draft;
    }
    void refresh_legacy_settings(std::optional<LegacyPauseSettings> current);
    void mark_applied(const GraphicsSettings &settings) {
        applied = settings;
        apply_focused = false;
    }

    GraphicsSettings draft;
    std::wstring status;

private:
    enum class Page { Pause, Controls, Gameplay, Graphics, Audio, Accessibility, Exit, LoadConfirm };
    bool in_options() const { return page >= Page::Controls && page <= Page::Accessibility; }
    bool has_changes() const { return draft != applied; }
    unsigned row_count() const;
    int row_height() const;
    void reveal_selection();
    void open(Page next);
    PauseAction activate(int direction);

    GraphicsSettings applied;
    Page page{Page::Pause};
    Page category{Page::Controls};
    unsigned selected{};
    int first_row{};
    bool apply_focused{};
};

} // namespace vcs
