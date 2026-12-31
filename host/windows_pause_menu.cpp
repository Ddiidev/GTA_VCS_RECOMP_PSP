#include "windows_pause_menu.hpp"
#include "../resources/menu_font.h"

#include <algorithm>
#include <array>
#include <string_view>

namespace vcs {
namespace {
constexpr int width_units = 960;
constexpr int height_units = 540;
constexpr int list_left = 86;
constexpr int list_right = 874;
constexpr int list_top = 158;
constexpr auto ink = RGB(12, 41, 44);
constexpr auto highlight = RGB(174, 47, 100);
constexpr auto paper = RGB(228, 247, 238);
constexpr auto white = RGB(255, 255, 255);

constexpr std::array pause_labels{L"Continuar", L"Mapa", L"Estatísticas", L"Opções", L"Carregar jogo",
    L"Menus do jogo", L"Sair"};
constexpr std::array tabs{L"Controles", L"Gameplay", L"Gráficos", L"Áudio", L"Acessibilidade"};
constexpr std::array graphics_labels{L"Resolução interna", L"Filtro de texturas", L"Mipmaps",
    L"Antialiasing (FXAA)", L"Filtro anisotrópico", L"AMD FSR", L"NVIDIA DLSS", L"Geração de quadros",
    L"Tela cheia", L"Resolução de saída", L"Filtro de escala", L"Distância de desenho", L"Alcance dos modelos (LOD)",
    L"Apresentação DX12"};
constexpr std::array anisotropy_levels{1u, 2u, 4u, 8u, 16u};
constexpr std::array frame_rate_limits{30u, 60u, 120u, 200u, 240u, 0u};
constexpr std::array gameplay_labels{L"Limite de quadros", L"Exibir FPS"};
constexpr std::array audio_labels{L"Volume geral", L"Volume da música", L"Volume dos efeitos",
    L"Estação de rádio", L"Faixas personalizadas", L"Tela de áudio do PSP"};
constexpr std::array radio_stations{L"Flash FM", L"V Rock", L"Paradise", L"VCPR", L"VCFL Radio",
    L"The Wave 103", L"Fresh 105 FM", L"Espantoso", L"Emotion 98.3", L"Desligada"};
constexpr unsigned radio_off = radio_stations.size() - 1u;
constexpr std::array controls_labels{L"Sensibilidade do mouse", L"Inverter câmera vertical",
    L"Esquema de controle (PSP)", L"Inverter mira (PSP)", L"Movimento (PSP)", L"Diagrama de botões (PSP)"};
constexpr std::array accessibility_labels{L"Proporção da imagem", L"Legendas", L"Brilho", L"HUD", L"Radar"};
constexpr std::array radar_labels{L"Mapa e pontos", L"Somente pontos", L"Desligado"};
constexpr int settings_top = 166;
constexpr int settings_row_height = 36;
constexpr int visible_rows = 8;
constexpr int settings_bottom = settings_top + visible_rows * settings_row_height;
constexpr int tab_width = (list_right - list_left) / static_cast<int>(tabs.size());
constexpr RECT apply_button{540, 460, list_right, 496};
constexpr auto pink = RGB(149, 34, 89);
constexpr auto selection_edge = RGB(32, 107, 105);
constexpr std::array exit_labels{L"Voltar ao jogo", L"Encerrar o jogo"};
constexpr std::array load_labels{L"Voltar", L"Carregar jogo"};

constexpr RECT map_area{99, 124, 591, 502};
constexpr RECT map_sidebar{698, 126, 928, 496};
constexpr int map_sidebar_offset = 96;
constexpr int map_options_top = 358;
constexpr int map_option_height = 25;
constexpr unsigned map_legend_rows = 7;
constexpr std::array map_extra_labels{L"Desligados", L"Acrobacias únicas", L"Destruições", L"Balões vermelhos"};

struct MapLegendRow {
    int id;
    const wchar_t *label;
    const wchar_t *symbol;
    COLORREF color;
};

constexpr MapLegendRow map_legend[] = {
    {2, L"Posição do jogador", L"↑", RGB(174, 47, 100)},
    {16, L"Marcador do jogador", L"◆", RGB(176, 41, 53)},
    {-1, L"Destino", L"◆", RGB(218, 159, 38)}, {-2, L"Objetivo", L"◆", RGB(176, 41, 53)},
    {4, L"Loja de armas", L"■", ink}, {5, L"Loja de ferramentas", L"■", ink},
    {6, L"Casa segura", L"⌂", ink}, {7, L"Ponto de interesse", L"●", ink},
    {8, L"Funilaria", L"■", RGB(176, 41, 53)}, {9, L"Telefone", L"☎", ink},
    {10, L"Loja de bombas", L"●", ink}, {11, L"Loja de roupas", L"■", ink},
    {12, L"Bônus", L"+", ink}, {29, L"Local de império", L"◆", ink},
    {30, L"Império danificado", L"◆", RGB(176, 41, 53)},
    {31, L"Império em construção", L"◆", RGB(174, 112, 25)},
    {32, L"Local de império", L"◆", ink}, {33, L"Local de império", L"◆", ink},
    {34, L"Local de império", L"◆", ink},
    {35, L"Bryan Forbes", L"»", ink}, {36, L"Gonzalez", L"»", ink},
    {37, L"Lance Vance", L"»", ink}, {38, L"Louise Cassidy-Williams", L"»", ink},
    {39, L"Marty J. Williams", L"»", ink}, {40, L"Phil Cassidy", L"»", ink},
    {41, L"Reni Wassulmaier", L"»", ink}, {42, L"Ricardo Diaz", L"»", ink},
    {43, L"Sgt. Jerry Martinez", L"»", RGB(148, 101, 24)},
    {44, L"Armando e Diego Mendez", L"»", ink}, {45, L"Umberto Robina", L"»", ink},
    {46, L"Aeroporto", L"✈", ink}, {47, L"Stonewall J’s", L"»", ink},
    {48, L"Acrobacias únicas", L"◆", ink}, {49, L"Destruições", L"◆", ink},
    {50, L"Balões vermelhos", L"●", RGB(176, 41, 53)},
};

bool map_marker_visible(const GuestMapView &map, int id) {
    if (id == 2) {
        // Directional variants of the player arrow share its legend label.
        constexpr std::uint64_t player_arrows = 0xffull << (21 + 2);
        return (map.markers & (player_arrows | (1ull << (2 + 2)))) != 0;
    }
    return (map.markers & (1ull << (id + 2))) != 0;
}

unsigned map_legend_size(const GuestMapView &map) {
    return static_cast<unsigned>(std::count_if(std::begin(map_legend), std::end(map_legend),
        [&](const MapLegendRow &entry) { return map_marker_visible(map, entry.id); }));
}

RECT design_viewport(int width, int height) {
    const int fitted_width = std::max(1, std::min(width, MulDiv(height, width_units, height_units)));
    const int fitted_height = std::max(1, std::min(height, MulDiv(width, height_units, width_units)));
    const int left = (width - fitted_width) / 2;
    const int top = (height - fitted_height) / 2;
    return {left, top, left + fitted_width, top + fitted_height};
}

bool design_point(int &x, int &y, int width, int height) {
    if (width <= 0 || height <= 0) return false;
    const RECT area = design_viewport(width, height);
    if (!PtInRect(&area, {x, y})) return false;
    x = (x - area.left) * width_units / (area.right - area.left);
    y = (y - area.top) * height_units / (area.bottom - area.top);
    return true;
}

RECT scale_design_rect(RECT rect, int width, int height) {
    const RECT area = design_viewport(width, height);
    const int span_x = area.right - area.left;
    const int span_y = area.bottom - area.top;
    return {area.left + MulDiv(rect.left, span_x, width_units), area.top + MulDiv(rect.top, span_y, height_units),
            area.left + MulDiv(rect.right, span_x, width_units), area.top + MulDiv(rect.bottom, span_y, height_units)};
}

void fill(HDC context, RECT rect, COLORREF color) {
    const auto brush = CreateSolidBrush(color);
    if (brush) {
        FillRect(context, &rect, brush);
        DeleteObject(brush);
    }
}

void text(HDC context, std::wstring_view value, RECT bounds, COLORREF color, UINT flags = DT_LEFT) {
    SetTextColor(context, color);
    DrawTextW(context, value.data(), static_cast<int>(value.size()), &bounds,
              flags | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
}

const wchar_t *toggle(bool value) { return value ? L"Ligado" : L"Desligado"; }

bool dx12_suspends_fxaa(const RenderingConfiguration &rendering) {
    return rendering.backend == RenderingBackend::DirectX12 &&
        (rendering.fsr1 != Fsr1Quality::Off || rendering.fsr_temporal != Fsr1Quality::Off ||
         rendering.dlss != DlssQuality::Off || rendering.frame_generation);
}

void use_design_coordinates(HDC dc, int width, int height) {
    const RECT area = design_viewport(width, height);
    SetMapMode(dc, MM_ANISOTROPIC);
    SetWindowExtEx(dc, width_units, height_units, nullptr);
    SetViewportExtEx(dc, area.right - area.left, area.bottom - area.top, nullptr);
    SetViewportOrgEx(dc, area.left, area.top, nullptr);
    SetBkMode(dc, TRANSPARENT);
}

void draw_palm(HDC dc, int x, int y, int scale) {
    constexpr POINT shape[]{{-12, 126}, {-3, 73}, {9, 26}, {17, 10}, {-13, 17},
        {-42, 35}, {-29, 11}, {-5, 1}, {12, 1}, {-13, -11}, {-43, -11}, {-22, -24},
        {3, -22}, {24, -7}, {26, -25}, {46, -40}, {76, -42}, {50, -26}, {34, -6},
        {62, -18}, {86, -10}, {105, 7}, {79, 1}, {49, 3}, {33, 9}, {57, 14},
        {80, 36}, {87, 60}, {67, 43}, {47, 31}, {25, 19}, {14, 57}, {8, 100}, {7, 126}};
    POINT silhouette[std::size(shape)];
    for (unsigned i = 0; i < std::size(shape); ++i) {
        silhouette[i] = {x + shape[i].x * scale / 100, y + shape[i].y * scale / 100};
    }
    Polygon(dc, silhouette, static_cast<int>(std::size(silhouette)));
}

HFONT item_font(int height, int weight = FW_NORMAL) {
    return CreateFontW(-height, 0, 0, 0, weight, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, 0, L"Segoe UI");
}

HFONT menu_font(int height) {
    static const auto font = [] {
        const auto module = GetModuleHandleW(nullptr);
        const auto resource = FindResourceW(module, MAKEINTRESOURCEW(VCS_MENU_FONT), MAKEINTRESOURCEW(10));
        if (!resource) return static_cast<HANDLE>(nullptr);
        const auto data = LoadResource(module, resource);
        if (!data) return static_cast<HANDLE>(nullptr);
        DWORD fonts{};
        return AddFontMemResourceEx(LockResource(data), SizeofResource(module, resource), nullptr, &fonts);
    }();
    return CreateFontW(-height, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, 0,
        font ? L"Pricedown" : L"Segoe UI");
}

void shadow_text(HDC dc, std::wstring_view value, RECT bounds, COLORREF color, UINT flags = DT_LEFT) {
    if (color == white) {
        for (const POINT offset : {POINT{-1, 0}, POINT{1, 0}, POINT{0, -1}, POINT{1, 2}}) {
            RECT shadow = bounds;
            OffsetRect(&shadow, offset.x, offset.y);
            text(dc, value, shadow, ink, flags);
        }
    }
    text(dc, value, bounds, color, flags);
}

void draw_selection(HDC dc, RECT row) {
    const int saved = SaveDC(dc);
    if (!saved) return;
    const auto brush = CreateSolidBrush(pink);
    const auto pen = CreatePen(PS_SOLID, 2, selection_edge);
    SelectObject(dc, brush);
    SelectObject(dc, pen);
    constexpr int cell = 7;
    const POINT points[]{{row.left + 7, row.top + 1}, {row.right - 1, row.top + 3},
                         {row.right - 8, row.bottom - 3}, {row.left + 1, row.bottom - 1}};
    Polygon(dc, points, static_cast<int>(std::size(points)));
    SetDCBrushColor(dc, RGB(160, 42, 99));
    const auto checker = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    for (int y = row.top + 6; y + cell < row.bottom - 4; y += cell) {
        for (int x = row.left + 10 + (y % 2) * cell; x + cell < row.right - 10; x += cell * 2) {
            const RECT square{x, y, x + cell, y + cell};
            FillRect(dc, &square, checker);
        }
    }
    RestoreDC(dc, saved);
    DeleteObject(pen);
    DeleteObject(brush);
}
} // namespace

void draw_pause_background(HDC dc, int width, int height, const wchar_t *title, const wchar_t *help) {
    const int saved = SaveDC(dc);
    if (!saved) return;
    fill(dc, {0, 0, width, height}, RGB(14, 45, 47));
    use_design_coordinates(dc, width, height);
    for (int y = 0; y < height_units; y += 6) {
        fill(dc, {0, y, width_units, y + 6},
             RGB(193 - y * 121 / height_units, 238 - y * 65 / height_units, 221 - y * 63 / height_units));
    }
    const auto sun = CreateSolidBrush(RGB(251, 218, 177));
    SelectObject(dc, sun);
    SelectObject(dc, GetStockObject(NULL_PEN));
    Ellipse(dc, 732, 115, 848, 231);
    const auto waterfront = CreateSolidBrush(RGB(89, 184, 168));
    SelectObject(dc, waterfront);
    const POINT shoreline[]{{0, 411}, {170, 391}, {383, 414}, {602, 370}, {960, 393}, {960, 540}, {0, 540}};
    Polygon(dc, shoreline, static_cast<int>(std::size(shoreline)));
    const auto palms = CreateSolidBrush(RGB(67, 158, 148));
    SelectObject(dc, palms);
    draw_palm(dc, -16, 354, 126);
    draw_palm(dc, 887, 383, 130);
    fill(dc, {0, 0, width_units, 118}, RGB(210, 243, 231));
    fill(dc, {0, 0, width_units, 8}, highlight);
    fill(dc, {0, 109, width_units, 117}, RGB(35, 126, 118));
    const auto title_font = menu_font(43);
    const auto brand_font = menu_font(20);
    const auto help_font = item_font(18, FW_SEMIBOLD);
    if (title_font) SelectObject(dc, title_font);
    text(dc, title, {list_left, 25, 700, 97}, ink);
    if (brand_font) SelectObject(dc, brand_font);
    text(dc, L"VICE CITY STORIES", {650, 25, list_right, 97}, ink, DT_RIGHT);
    fill(dc, {list_left, 503, list_right, 534}, paper);
    if (help_font) SelectObject(dc, help_font);
    text(dc, help, {list_left + 12, 503, list_right - 12, 534}, ink);
    RestoreDC(dc, saved);
    DeleteObject(sun);
    DeleteObject(waterfront);
    DeleteObject(palms);
    DeleteObject(title_font);
    DeleteObject(brand_font);
    DeleteObject(help_font);
}

RECT WindowsPauseMap::viewport(int width, int height) const {
    return scale_design_rect(map_area, width, height);
}

RECT WindowsPauseMap::guest_frame(int width, int height) const {
    // The PSP map fills 480 × 224 guest pixels. Framebuffer allocation can be
    // square on DX12, so use guest coordinates for display geometry.
    constexpr int guest_width = 480;
    constexpr int guest_height = 272;
    constexpr int map_height = 224;
    const RECT area = viewport(width, height);
    const int base_height = area.bottom - area.top;
    const int full_width = MulDiv(base_height, guest_width, map_height);
    const int full_height = MulDiv(base_height, guest_height, map_height);
    const int left = (area.left + area.right - full_width) / 2;
    const int top = area.top;
    return {left, top, left + full_width, top + full_height};
}

MapAction WindowsPauseMap::key(WPARAM key) {
    switch (key) {
    case 'L': show_legend = !show_legend; return MapAction::None;
    case VK_PRIOR: legend_page = std::max(0, legend_page - 1); return MapAction::None;
    case VK_NEXT:
        if (static_cast<unsigned>(legend_page + 1) * map_legend_rows < map_legend_size(guest)) ++legend_page;
        return MapAction::None;
    case VK_OEM_PLUS: case VK_ADD: return MapAction::ZoomIn;
    case VK_OEM_MINUS: case VK_SUBTRACT: return MapAction::ZoomOut;
    case 'E': return MapAction::Extras;
    case 'I': return guest.empire_available ? MapAction::Empire : MapAction::None;
    case VK_RETURN: return MapAction::Waypoint;
    default: return MapAction::None;
    }
}

MapAction WindowsPauseMap::click(int x, int y, int width, int height) {
    if (!design_point(x, y, width, height)) return MapAction::None;
    const int logical_x = x + map_sidebar_offset;
    const int logical_y = y;
    if (logical_x < map_sidebar.left || logical_x >= map_sidebar.right) return MapAction::None;
    if (logical_y >= 134 && logical_y < 166) return key('L');
    if (logical_y >= 310 && logical_y < 334) return key(logical_x < 812 ? VK_PRIOR : VK_NEXT);
    if (logical_y < map_options_top) return MapAction::None;
    switch ((logical_y - map_options_top) / map_option_height) {
    case 0: return key('E');
    case 1: return key('I');
    case 2: return logical_x < 812 ? MapAction::ZoomOut : MapAction::ZoomIn;
    case 3: return key(VK_RETURN);
    default: return MapAction::None;
    }
}

void WindowsPauseMap::draw(HDC dc, int width, int height) const {
    draw_pause_background(dc, width, height, L"Mapa", L"Setas Mover    Roda do mouse Zoom    Esc Voltar");
    const int saved = SaveDC(dc);
    if (!saved) return;
    use_design_coordinates(dc, width, height);
    fill(dc, map_area, RGB(24, 8, 31));
    SetWindowOrgEx(dc, map_sidebar_offset, 0, nullptr);
    fill(dc, map_sidebar, paper);
    const auto title_font = menu_font(21);
    const auto body_font = item_font(15);
    if (title_font) SelectObject(dc, title_font);
    text(dc, L"Legenda", {710, 134, 874, 163}, ink);
    if (body_font) SelectObject(dc, body_font);
    text(dc, show_legend ? L"L · Ocultar" : L"L · Exibir", {830, 134, 916, 163}, ink, DT_RIGHT);

    const unsigned count = map_legend_size(guest);
    const unsigned last_page = count ? (count - 1) / map_legend_rows : 0;
    const unsigned page = std::min<unsigned>(legend_page, last_page);
    if (show_legend) {
        unsigned index = 0;
        int y = 166;
        for (const auto &entry : map_legend) {
            if (!map_marker_visible(guest, entry.id)) continue;
            if (index++ < page * map_legend_rows) continue;
            if (index > (page + 1) * map_legend_rows) break;
            text(dc, entry.symbol, {708, y, 730, y + 20}, entry.color, DT_CENTER);
            text(dc, entry.label, {735, y, 916, y + 20}, ink);
            y += 20;
        }
        if (last_page) {
            const auto pages = L"‹     " + std::to_wstring(page + 1) + L" / " +
                std::to_wstring(last_page + 1) + L"     ›";
            text(dc, pages, {710, 310, 916, 334}, ink, DT_CENTER);
        }
    }

    if (title_font) SelectObject(dc, title_font);
    text(dc, L"Opções", {710, 330, 916, 356}, ink);
    if (body_font) SelectObject(dc, body_font);
    const std::array options{
        std::wstring(map_extra_labels[std::clamp(guest.extras + 1, 0, 3)]),
        std::wstring(guest.empire_available ? (guest.empire_visible ? L"Ligados" : L"Desligados") : L"Bloqueados"),
        L"−     " + std::to_wstring(guest.zoom_percent) + L"%     +",
        std::wstring(L"Enter")};
    const std::array captions{L"E · Extras", L"I · Impérios", L"Zoom", guest.waypoint ? L"Retirar sinal" : L"Colocar sinal"};
    for (unsigned i = 0; i < captions.size(); ++i) {
        const int y = map_options_top + static_cast<int>(i) * map_option_height;
        fill(dc, {708, y, 918, y + map_option_height - 2}, RGB(207, 236, 223));
        text(dc, captions[i], {713, y, 850, y + map_option_height - 2}, ink);
        text(dc, options[i], {770, y, 913, y + map_option_height - 2}, ink, DT_RIGHT);
    }
    RestoreDC(dc, saved);
    if (title_font) DeleteObject(title_font);
    if (body_font) DeleteObject(body_font);
}

void WindowsSaveSlots::draw(HDC dc, int width, int height) const {
    draw_pause_background(dc, width, height, saving ? L"Salvar jogo" : L"Carregar jogo",
                          L"↑ ↓ Navegar    Enter Selecionar    Esc Voltar");
    const int saved = SaveDC(dc);
    if (!saved) return;
    use_design_coordinates(dc, width, height);
    const auto font = item_font(23);
    if (font) SelectObject(dc, font);
    if (labels.empty())
        text(dc, L"Nenhum jogo salvo.", {list_left, 145, list_right, 195}, ink);
    const unsigned first = selected >= 8 ? selected - 7 : 0;
    for (unsigned i = first; i < labels.size() && i < first + 8; ++i) {
        const int y = list_top + static_cast<int>(i - first) * 38;
        fill(dc, {list_left, y, list_right, y + 35}, i == selected ? highlight : paper);
        text(dc, labels[i], {list_left + 16, y, list_right - 16, y + 35}, i == selected ? white : ink);
    }
    if (confirming)
        text(dc, L"Substituir o save? Enter confirma. Esc volta aos slots.",
             {list_left, 455, list_right, 489}, ink);
    RestoreDC(dc, saved);
    DeleteObject(font);
}

void WindowsSaveSlots::key(WPARAM key) {
    if (key == VK_ESCAPE) {
        if (confirming) confirming = false;
        else result = -1;
    } else if (!labels.empty()) {
        if (key == VK_RETURN || key == VK_SPACE) {
            if (saving && !confirming && labels[selected].ends_with(L"ocupado")) confirming = true;
            else result = static_cast<int>(selected);
        } else if (!confirming && key == VK_UP) {
            selected = static_cast<unsigned>((selected + labels.size() - 1) % labels.size());
        } else if (!confirming && key == VK_DOWN) {
            selected = static_cast<unsigned>((selected + 1) % labels.size());
        }
    }
}

void WindowsSaveSlots::pointer(int x, int y, int width, int height, bool click) {
    if (!design_point(x, y, width, height)) return;
    if (x < list_left || x >= list_right || y < list_top || y >= list_top + 8 * 38) return;
    const unsigned first = selected >= 8 ? selected - 7 : 0;
    const auto row = static_cast<unsigned>((y - list_top) / 38);
    if (confirming) {
        if (click && first + row == selected) key(VK_RETURN);
        return;
    }
    if (first + row >= labels.size()) return;
    selected = first + row;
    if (click) key(VK_RETURN);
}

unsigned WindowsPauseMenu::row_count() const {
    switch (page) {
    case Page::Pause: return pause_labels.size();
    case Page::Controls: return draft.legacy ? controls_labels.size() : 2u;
    case Page::Gameplay: return gameplay_labels.size();
    case Page::Graphics:
        return draft.rendering.backend == RenderingBackend::Vulkan ||
                (draft.rendering.backend == RenderingBackend::DirectX12 && draft.rendering.dx12_ge_color)
            ? graphics_labels.size() : graphics_labels.size() - 1u;
    case Page::Audio: return draft.legacy ? audio_labels.size() : 1u;
    case Page::Accessibility: return draft.legacy ? accessibility_labels.size() : 1u;
    case Page::Exit: return exit_labels.size();
    case Page::LoadConfirm: return load_labels.size();
    }
    return 0;
}

void WindowsPauseMenu::refresh_legacy_settings(std::optional<LegacyPauseSettings> current) {
    if (current && applied.legacy && draft.legacy) {
        const auto refresh = [&](auto field) {
            if ((*draft.legacy).*field == (*applied.legacy).*field)
                (*draft.legacy).*field = (*current).*field;
        };
        refresh(&LegacyPauseSettings::subtitles);
        refresh(&LegacyPauseSettings::brightness);
        refresh(&LegacyPauseSettings::radar);
        refresh(&LegacyPauseSettings::hud);
        refresh(&LegacyPauseSettings::music_volume);
        refresh(&LegacyPauseSettings::sfx_volume);
        refresh(&LegacyPauseSettings::control_scheme_one);
        refresh(&LegacyPauseSettings::invert_aim);
        refresh(&LegacyPauseSettings::dpad_movement);
        if ((draft.legacy->radio_station == applied.legacy->radio_station &&
             draft.legacy->custom_tracks == applied.legacy->custom_tracks) ||
            (draft.legacy->custom_tracks && !current->custom_tracks_available)) {
            draft.legacy->radio_station = current->radio_station;
            draft.legacy->custom_tracks = current->custom_tracks;
        }
        draft.legacy->custom_tracks_available = current->custom_tracks_available;
    } else {
        draft.legacy = current;
    }
    applied.legacy = current;
    selected = std::min(selected, row_count() - 1u);
    reveal_selection();
    apply_focused = false;
    status.clear();
}

int WindowsPauseMenu::row_height() const {
    return in_options() ? settings_row_height : 47;
}

void WindowsPauseMenu::open(Page next) {
    page = next;
    if (in_options()) category = page;
    selected = 0;
    first_row = 0;
    apply_focused = false;
    status.clear();
}

void WindowsPauseMenu::reveal_selection() {
    const int row = static_cast<int>(selected);
    const int last = std::max(0, static_cast<int>(row_count()) - visible_rows);
    first_row = std::clamp(first_row, std::max(0, row - visible_rows + 1), std::min(row, last));
}

void WindowsPauseMenu::scroll(int steps) {
    if (!in_options() || !steps) return;
    const int last = std::max(0, static_cast<int>(row_count()) - visible_rows);
    first_row = std::clamp(first_row - steps, 0, last);
    selected = std::clamp(static_cast<int>(selected), first_row, first_row + visible_rows - 1);
    apply_focused = false;
}

PauseAction WindowsPauseMenu::activate(int direction) {
    const bool confirm = direction == 0;
    if (apply_focused && has_changes()) return confirm ? PauseAction::Apply : PauseAction::None;
    if (in_options()) status.clear();
    const int step = direction < 0 ? -1 : 1;
    switch (page) {
    case Page::Pause:
        if (!confirm) break;
        switch (selected) {
        case 0: return PauseAction::Resume;
        case 1: return PauseAction::Map;
        case 2: return PauseAction::Statistics;
        case 3: open(category); break;
        case 4: open(Page::LoadConfirm); break;
        case 5: return PauseAction::Legacy;
        case 6: open(Page::Exit); break;
        }
        break;
    case Page::Graphics:
        if (selected == 0) {
            if (draft.rendering.fsr1 != Fsr1Quality::Off || draft.rendering.fsr_temporal != Fsr1Quality::Off ||
                draft.rendering.dlss != DlssQuality::Off) break;
            auto &rendering = draft.rendering;
            using Mode = InternalResolutionMode;
            constexpr std::array modes{Mode::PspNative, Mode::Scale, Mode::Scale, Mode::Scale, Mode::Scale,
                                       Mode::Desktop, Mode::Hd720, Mode::Custom};
            const int count = static_cast<int>(modes.size());
            const auto found = std::find(modes.begin(), modes.end(), rendering.internal_resolution_mode);
            int mode = rendering.internal_resolution_mode == Mode::Scale
                ? std::clamp(static_cast<int>(rendering.internal_scale), 1, 4)
                : static_cast<int>(found - modes.begin());
            mode = (mode + step + count) % count;
            rendering.internal_resolution_mode = modes[mode];
            if (mode > 0 && mode < 5) rendering.internal_scale = static_cast<unsigned>(mode);
        } else if (selected == 1) {
            auto &filter = draft.rendering.texture_filter;
            filter = static_cast<TextureFilter>((static_cast<int>(filter) + step + 3) % 3);
        } else if (selected == 2) {
            auto &mips = draft.rendering.mipmapping;
            mips = static_cast<MipmapMode>((static_cast<int>(mips) + step + 3) % 3);
        } else if (selected == 3) {
            if (!dx12_suspends_fxaa(draft.rendering)) {
                draft.rendering.smaa = !draft.rendering.smaa;
                if (draft.rendering.backend == RenderingBackend::DirectX12 && draft.rendering.smaa &&
                    draft.rendering.dx12_window_copy) {
                    draft.rendering.dx12_window_copy = false;
                    status = L"O FXAA ativou a apresentação direta.";
                }
            }
        } else if (selected == 4) {
            const auto levels = static_cast<int>(anisotropy_levels.size());
            const auto found = std::find(anisotropy_levels.begin(), anisotropy_levels.end(),
                                         draft.rendering.anisotropic_filtering);
            const int index = found == anisotropy_levels.end() ? 0 : static_cast<int>(found - anisotropy_levels.begin());
            draft.rendering.anisotropic_filtering = anisotropy_levels[(index + step + levels) % levels];
        } else if (selected == 5) {
            auto &r = draft.rendering;
            if (draft.fsr_temporal_available) {
                const int mode = r.fsr1 != Fsr1Quality::Off
                    ? 3 + static_cast<int>(r.fsr1) : static_cast<int>(r.fsr_temporal);
                const int choice = (mode + step + 7) % 7;
                r.fsr_temporal = choice <= 3 ? static_cast<Fsr1Quality>(choice) : Fsr1Quality::Off;
                r.fsr1 = choice > 3 ? static_cast<Fsr1Quality>(choice - 3) : Fsr1Quality::Off;
            } else {
                r.fsr1 = static_cast<Fsr1Quality>((static_cast<int>(r.fsr1) + step + 4) % 4);
                r.fsr_temporal = Fsr1Quality::Off;
            }
            if (r.fsr1 != Fsr1Quality::Off || r.fsr_temporal != Fsr1Quality::Off) r.dlss = DlssQuality::Off;
            if (r.backend == RenderingBackend::DirectX12 && r.fsr1 != Fsr1Quality::Off && r.frame_generation) {
                r.frame_generation = false;
                status = L"O FSR 1 desativou o XeSS-FG.";
            }
            if (r.backend == RenderingBackend::DirectX12 && r.fsr1 != Fsr1Quality::Off && r.dx12_window_copy) {
                r.dx12_window_copy = false;
                status = L"O FSR 1 ativou a apresentação direta.";
            }
        } else if (selected == 6) {
            if (!draft.dlss_available) break;
            auto &dlss = draft.rendering.dlss;
            dlss = static_cast<DlssQuality>((static_cast<int>(dlss) + step + 4) % 4);
            if (dlss != DlssQuality::Off)
                draft.rendering.fsr1 = draft.rendering.fsr_temporal = Fsr1Quality::Off;
        } else if (selected == 7) {
            if (draft.frame_generation_available) {
                draft.rendering.frame_generation = !draft.rendering.frame_generation;
                if (draft.rendering.backend == RenderingBackend::DirectX12 &&
                    draft.rendering.frame_generation) {
                    if (draft.dlss_available && !draft.dlss_fg_supported)
                        status = L"DLSS-FG requer RTX 40/50 no driver NVIDIA; XeSS-FG ativado.";
                    if (draft.rendering.dx12_window_copy) {
                        draft.rendering.dx12_window_copy = false;
                        status = draft.dlss_fg_supported
                            ? L"O DLSS-FG ativou a apresentação direta."
                            : L"O XeSS-FG ativou a apresentação direta.";
                    }
                    if (draft.rendering.fsr1 != Fsr1Quality::Off) {
                        draft.rendering.fsr1 = Fsr1Quality::Off;
                        status = draft.dlss_fg_supported
                            ? L"O DLSS-FG desativou o FSR 1."
                            : L"O XeSS-FG desativou o FSR 1.";
                    }
                }
            }
        } else if (selected == 8) {
            draft.fullscreen = !draft.fullscreen;
        } else if (selected == 9) {
            draft.resolution_mode = static_cast<DisplayResolutionMode>(
                (static_cast<int>(draft.resolution_mode) + step + 3) % 3);
        } else if (selected == 10) {
            draft.upscale_filter = draft.upscale_filter == DisplayUpscaleFilter::Nearest
                ? DisplayUpscaleFilter::Bilinear : DisplayUpscaleFilter::Nearest;
        } else if (selected == 11 || selected == 12) {
            auto &distance = selected == 11 ? draft.distance.world : draft.distance.lod;
            distance = std::clamp(distance + step * 0.5f, kMinGraphicsDistance, kMaxGraphicsDistance);
        } else if (selected == 13) {
            auto &rendering = draft.rendering;
            if (rendering.backend == RenderingBackend::DirectX12 && !rendering.dx12_window_copy &&
                (rendering.smaa || rendering.fsr1 != Fsr1Quality::Off)) {
                status = L"Desative FXAA e FSR 1 para usar a cópia assíncrona.";
                break;
            }
            rendering.dx12_window_copy = !rendering.dx12_window_copy;
            if (rendering.backend == RenderingBackend::DirectX12 && rendering.dx12_window_copy &&
                rendering.frame_generation) {
                rendering.frame_generation = false;
                status = L"A cópia assíncrona desativou o XeSS-FG.";
            }
        }
        break;
    case Page::Gameplay:
        if (selected == 0) {
            const auto current = std::find(frame_rate_limits.begin(), frame_rate_limits.end(), draft.frame_rate);
            const auto count = static_cast<int>(frame_rate_limits.size());
            const auto index = static_cast<int>(current - frame_rate_limits.begin());
            draft.frame_rate = frame_rate_limits[(index + step + count) % count];
        } else {
            draft.show_fps = !draft.show_fps;
        }
        break;
    case Page::Audio:
        if (selected == 0) {
            draft.volume = std::clamp(int(draft.volume) + step * 5, 0, 400);
        } else if (selected == 5) {
            if (confirm) return PauseAction::LegacyAudio;
        } else if (auto &legacy = draft.legacy) {
            if (selected <= 2) {
                auto &volume = selected == 1 ? legacy->music_volume : legacy->sfx_volume;
                volume = std::clamp(static_cast<int>(volume) + step * 8, 0, 127);
            } else if (selected == 3) {
                constexpr auto count = static_cast<int>(radio_stations.size());
                legacy->radio_station = (static_cast<int>(legacy->radio_station) + step + count) % count;
                legacy->custom_tracks = false;
            } else if (legacy->custom_tracks_available) {
                legacy->custom_tracks = !legacy->custom_tracks;
                legacy->radio_station = legacy->custom_tracks ? radio_off : 0u;
            }
        }
        break;
    case Page::Controls:
        if (selected == 0) draft.mouse_sensitivity = std::clamp(int(draft.mouse_sensitivity) + step, 1, 100);
        else if (selected == 1) draft.invert_camera_y = !draft.invert_camera_y;
        else if (selected == 5) {
            if (confirm) return PauseAction::LegacyControls;
        } else if (auto &legacy = draft.legacy) {
            if (selected == 2) legacy->control_scheme_one = !legacy->control_scheme_one;
            else if (selected == 3) legacy->invert_aim = !legacy->invert_aim;
            else legacy->dpad_movement = !legacy->dpad_movement;
        }
        break;
    case Page::Accessibility:
        if (selected == 0) {
            draft.aspect_mode = draft.aspect_mode == DisplayAspectMode::Preserve
                ? DisplayAspectMode::Stretch : DisplayAspectMode::Preserve;
        } else if (auto &legacy = draft.legacy) {
            switch (selected) {
            case 1: legacy->subtitles = !legacy->subtitles; break;
            case 2: legacy->brightness = std::clamp(static_cast<int>(legacy->brightness) + step * 32, 128, 384); break;
            case 3: legacy->hud = !legacy->hud; break;
            case 4: legacy->radar = (static_cast<int>(legacy->radar) + step + 3) % 3; break;
            }
        }
        break;
    case Page::Exit:
        if (confirm && selected == 1) return PauseAction::Quit;
        if (confirm) return PauseAction::Resume;
        break;
    case Page::LoadConfirm:
        if (confirm && selected == 1) return PauseAction::Load;
        if (confirm) open(Page::Pause);
        break;
    }
    return PauseAction::None;
}

PauseAction WindowsPauseMenu::key(WPARAM key) {
    switch (key) {
    case VK_ESCAPE:
        if (page == Page::Pause) return PauseAction::Resume;
        if (in_options()) {
            open(Page::Pause);
            selected = 3;
        } else open(Page::Pause);
        break;
    case 'Q':
    case 'E':
        if (in_options()) {
            const int count = static_cast<int>(tabs.size());
            const int index = static_cast<int>(page) - static_cast<int>(Page::Controls);
            const int step = key == 'E' ? 1 : -1;
            open(static_cast<Page>(static_cast<int>(Page::Controls) + (index + step + count) % count));
        }
        break;
    case VK_TAB:
        if (in_options() && has_changes()) {
            apply_focused = !apply_focused;
            break;
        }
        [[fallthrough]];
    case VK_UP:
    case VK_DOWN:
        if (apply_focused) {
            apply_focused = false;
            break;
        }
        selected = (selected + (key == VK_UP ? row_count() - 1u : 1u)) % row_count();
        reveal_selection();
        break;
    case VK_LEFT: return activate(-1);
    case VK_RIGHT: return activate(1);
    case VK_SPACE:
    case VK_RETURN: return activate(0);
    }
    return PauseAction::None;
}

PauseAction WindowsPauseMenu::pointer(int x, int y, int width, int height, bool click) {
    if (!design_point(x, y, width, height)) return PauseAction::None;
    if (in_options()) {
        if (y >= 123 && y < 159 && x >= list_left &&
            x < list_left + tab_width * static_cast<int>(tabs.size())) {
            const auto tab = static_cast<Page>(static_cast<int>(Page::Controls) + (x - list_left) / tab_width);
            if (click && tab != page) open(tab);
            return PauseAction::None;
        }
        if (has_changes() && PtInRect(&apply_button, {x, y})) {
            apply_focused = true;
            return click ? PauseAction::Apply : PauseAction::None;
        }
        if (y >= settings_top && y < settings_bottom && x >= list_right && x < list_right + 16) {
            const int last = static_cast<int>(row_count()) - visible_rows;
            if (click && last > 0) {
                const int target = MulDiv(y - settings_top, last, settings_bottom - settings_top - 1);
                scroll(first_row - target);
            }
            return PauseAction::None;
        }
        if (y >= settings_bottom) return PauseAction::None;
    }
    const int top = in_options() ? settings_top : list_top;
    if (x < list_left || x >= list_right || y < top) return PauseAction::None;
    const auto row = static_cast<unsigned>(first_row + (y - top) / row_height());
    if (row >= row_count()) return PauseAction::None;
    apply_focused = false;
    selected = row;
    if (!click) return PauseAction::None;
    return activate(in_options() && x >= 545 && x < 600 ? -1 : 0);
}

void WindowsPauseMenu::draw(HDC dc, int width, int height) const {
    draw_pause_background(dc, width, height, in_options() ? L"Opções" : L"Pausa",
        in_options() ? L"Q / E Abas     ↑ ↓ Navegar     ← → Ajustar     Esc Voltar"
                     : L"↑ ↓ Navegar     Enter Selecionar     Esc Voltar");
    const int saved = SaveDC(dc);
    if (!saved) return;
    use_design_coordinates(dc, width, height);
    const auto body_font = item_font(in_options() ? 22 : 24);
    const auto label_font = item_font(20, FW_SEMIBOLD);
    if (body_font) SelectObject(dc, body_font);

    const auto boolean = [](bool value) { return std::wstring(toggle(value)); };
    std::span<const wchar_t *const> labels;
    std::array<std::wstring, graphics_labels.size()> values;
    std::wstring_view heading;
    switch (page) {
    case Page::Pause: labels = pause_labels; break;
    case Page::Graphics: {
        labels = std::span{graphics_labels}.first(row_count());
        const auto &r = draft.rendering;
        switch (r.internal_resolution_mode) {
        case InternalResolutionMode::Desktop: values[0] = L"Área de trabalho"; break;
        case InternalResolutionMode::Hd720: values[0] = L"1280 × 720"; break;
        case InternalResolutionMode::PspNative: values[0] = L"480 × 272"; break;
        case InternalResolutionMode::Custom: values[0] = std::to_wstring(r.internal_width) + L" × " + std::to_wstring(r.internal_height); break;
        case InternalResolutionMode::Scale: values[0] = std::to_wstring(r.internal_scale) + L"×"; break;
        }
        if (r.fsr1 != Fsr1Quality::Off) values[0] = L"Automática (FSR 1)";
        if (r.fsr_temporal != Fsr1Quality::Off)
            values[0] = L"Automática (FSR temporal)";
        if (draft.dlss_available && r.dlss != DlssQuality::Off) values[0] = L"Automática (DLSS)";
        constexpr std::array filters{L"Do jogo", L"Nítido", L"Bilinear"};
        constexpr std::array mipmaps{L"Do jogo", L"Desligado", L"Ligado"};
        values[1] = filters[static_cast<unsigned>(r.texture_filter)];
        values[2] = mipmaps[static_cast<unsigned>(r.mipmapping)];
        values[3] = dx12_suspends_fxaa(r) ? L"Suspenso" : boolean(r.smaa);
        values[4] = r.anisotropic_filtering <= 1 ? L"Desligado" : std::to_wstring(r.anisotropic_filtering) + L"×";
        constexpr std::array fsr_modes{L"Desligado", L"Moderado", L"Qualidade", L"Alta qualidade"};
        if (r.fsr_temporal != Fsr1Quality::Off)
            values[5] = L"FSR temporal · " + std::wstring(fsr_modes[static_cast<unsigned>(r.fsr_temporal)]);
        else if (r.fsr1 != Fsr1Quality::Off)
            values[5] = L"FSR 1 · " + std::wstring(fsr_modes[static_cast<unsigned>(r.fsr1)]);
        else values[5] = fsr_modes[0];
        constexpr std::array dlss_modes{L"Desligado", L"Moderado", L"Qualidade", L"DLAA"};
        values[6] = draft.dlss_available ? dlss_modes[static_cast<unsigned>(r.dlss)] : L"Indisponível";
        values[7] = draft.frame_generation_available ? toggle(r.frame_generation) : L"Indisponível";
        constexpr std::array resolutions{L"480 × 272", L"Personalizada", L"Área de trabalho"};
        values[8] = boolean(draft.fullscreen);
        values[9] = resolutions[static_cast<unsigned>(draft.resolution_mode)];
        values[10] = draft.upscale_filter == DisplayUpscaleFilter::Bilinear ? L"Bilinear" : L"Nítido";
        const auto multiplier = [](float value) {
            const int rounded = static_cast<int>(value * 10.0f + 0.5f);
            return std::to_wstring(rounded / 10) + L"," + std::to_wstring(rounded % 10) + L"×";
        };
        values[11] = multiplier(draft.distance.world);
        values[12] = multiplier(draft.distance.lod);
        values[13] = r.dx12_window_copy ? L"Cópia assíncrona" : L"Direta";
        break;
    }
    case Page::Gameplay:
        labels = gameplay_labels;
        values[0] = draft.frame_rate ? std::to_wstring(draft.frame_rate) + L" FPS" : L"Sem limite";
        values[1] = boolean(draft.show_fps);
        break;
    case Page::Accessibility:
        labels = accessibility_labels;
        values[0] = draft.aspect_mode == DisplayAspectMode::Preserve ? L"Preservar" : L"Preencher";
        if (const auto &legacy = draft.legacy) {
            values[1] = boolean(legacy->subtitles);
            values[2] = std::to_wstring(((legacy->brightness - 128u) * 100u + 128u) / 256u) + L"%";
            values[3] = boolean(legacy->hud);
            values[4] = radar_labels[legacy->radar];
        }
        break;
    case Page::Audio:
        labels = audio_labels;
        values[0] = std::to_wstring(draft.volume) + L"%";
        if (const auto &legacy = draft.legacy) {
            values[1] = std::to_wstring((legacy->music_volume * 100u + 63u) / 127u) + L"%";
            values[2] = std::to_wstring((legacy->sfx_volume * 100u + 63u) / 127u) + L"%";
            values[3] = radio_stations[legacy->radio_station];
            values[4] = legacy->custom_tracks_available ? boolean(legacy->custom_tracks) : L"Indisponíveis";
        }
        break;
    case Page::Controls:
        labels = controls_labels;
        values[0] = std::to_wstring(draft.mouse_sensitivity);
        values[1] = boolean(draft.invert_camera_y);
        if (const auto &legacy = draft.legacy) {
            values[2] = legacy->control_scheme_one ? L"Configuração 1" : L"Configuração 2";
            values[3] = boolean(legacy->invert_aim);
            values[4] = legacy->dpad_movement ? L"Direcional" : L"Analógico";
        }
        break;
    case Page::Exit: labels = exit_labels; heading = L"Encerrar a sessão?"; break;
    case Page::LoadConfirm: labels = load_labels; heading = L"O progresso não salvo será perdido."; break;
    }
    if (in_options()) {
        if (label_font) SelectObject(dc, label_font);
        for (int i = 0; i < static_cast<int>(tabs.size()); ++i) {
            const int x = list_left + i * tab_width;
            const RECT tab{x, 123, x + tab_width - 4, 159};
            const bool active = static_cast<int>(page) == static_cast<int>(Page::Controls) + i;
            fill(dc, tab, active ? pink : paper);
            shadow_text(dc, tabs[i], tab, active ? white : ink, DT_CENTER);
        }
    } else if (!heading.empty()) {
        text(dc, heading, {list_left, 117, list_right, 150}, ink);
    }

    const auto last = in_options() ? std::min(row_count(), static_cast<unsigned>(first_row + visible_rows)) : row_count();
    for (auto i = static_cast<unsigned>(first_row); i < last; ++i) {
        const int y = (in_options() ? settings_top : list_top) + (static_cast<int>(i) - first_row) * row_height();
        const RECT row{list_left, y, list_right, y + row_height() - 4};
        const bool focused = i == selected && !apply_focused;
        const auto body = focused ? white : ink;
        if (focused) draw_selection(dc, row);
        else fill(dc, row, i % 2 ? RGB(194, 232, 222) : paper);
        if (body_font) SelectObject(dc, body_font);
        const auto *label = labels[i];
        if (page == Page::Graphics && i == 7 &&
            draft.rendering.backend == RenderingBackend::DirectX12) {
            label = draft.dlss_fg_supported ? L"Geração de quadros (DLSS-FG)" : L"Geração de quadros (XeSS-FG)";
        } else if (page == Page::Graphics && i == 13 &&
                   draft.rendering.backend == RenderingBackend::Vulkan) {
            label = L"Apresentação Vulkan";
        }
        const int label_right = values[i].empty() ? row.right - 18 : 535;
        shadow_text(dc, label, {row.left + 18, row.top, label_right, row.bottom}, body);
        if (!values[i].empty()) {
            shadow_text(dc, values[i], {605, row.top, row.right - 48, row.bottom}, body, DT_CENTER);
            const auto &rendering = draft.rendering;
            const bool auto_resolution = i == 0 && (rendering.fsr1 != Fsr1Quality::Off ||
                rendering.fsr_temporal != Fsr1Quality::Off || rendering.dlss != DlssQuality::Off);
            const bool fxaa_paused = i == 3 && dx12_suspends_fxaa(rendering);
            const bool unavailable = (i == 6 && !draft.dlss_available) ||
                (i == 7 && !draft.frame_generation_available);
            const bool custom_tracks_unavailable = page == Page::Audio && i == 4 &&
                draft.legacy && !draft.legacy->custom_tracks_available;
            const bool read_only = (page == Page::Graphics && (auto_resolution || fxaa_paused || unavailable)) ||
                custom_tracks_unavailable;
            if (!read_only) {
                shadow_text(dc, L"‹", {545, row.top, 600, row.bottom}, body, DT_CENTER);
                shadow_text(dc, L"›", {row.right - 46, row.top, row.right - 10, row.bottom}, body, DT_CENTER);
            }
        }
    }
    if (in_options() && row_count() > visible_rows) {
        const RECT track{list_right + 4, settings_top, list_right + 14, settings_bottom - 4};
        const int height = track.bottom - track.top;
        const int thumb_top = track.top + MulDiv(first_row, height, row_count());
        const int thumb_bottom = track.top + MulDiv(first_row + visible_rows, height, row_count());
        fill(dc, track, selection_edge);
        fill(dc, {track.left + 1, thumb_top + 1, track.right - 1, thumb_bottom - 1}, white);
    }
    if (body_font) SelectObject(dc, body_font);
    if (in_options() && has_changes()) {
        if (apply_focused) draw_selection(dc, apply_button);
        else fill(dc, apply_button, pink);
        shadow_text(dc, L"Aplicar alterações  ·  Tab + Enter", apply_button, white, DT_CENTER);
    }
    if (!status.empty())
        text(dc, status, {list_left, 458, has_changes() ? apply_button.left - 12 : list_right, 498}, ink);
    RestoreDC(dc, saved);
    if (label_font) DeleteObject(label_font);
    if (body_font) DeleteObject(body_font);
}
} // namespace vcs
