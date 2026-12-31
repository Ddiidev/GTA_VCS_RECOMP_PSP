#include "vcs_hdr_post.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>

namespace vcs {
namespace {

std::mutex &hdr_mutex() noexcept {
    static std::mutex mutex;
    return mutex;
}

HdrPostConfiguration &hdr_state() noexcept {
    static HdrPostConfiguration state;
    return state;
}

std::string trim(std::string_view view) {
    while (!view.empty() && std::isspace(static_cast<unsigned char>(view.front())))
        view.remove_prefix(1);
    while (!view.empty() && std::isspace(static_cast<unsigned char>(view.back())))
        view.remove_suffix(1);
    return std::string(view);
}

std::string lower_ascii(std::string_view view) {
    std::string out(view);
    for (char &ch : out)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return out;
}

bool parse_bool(std::string_view raw, bool fallback) noexcept {
    const std::string v = lower_ascii(trim(raw));
    if (v == "1" || v == "true" || v == "yes" || v == "on") return true;
    if (v == "0" || v == "false" || v == "no" || v == "off") return false;
    return fallback;
}

float parse_float(std::string_view raw, float fallback, float lo, float hi) noexcept {
    const std::string text = trim(raw);
    if (text.empty()) return fallback;
    char *end = nullptr;
    const float value = std::strtof(text.c_str(), &end);
    if (end == text.c_str() || *end != '\0') return fallback;
    return std::clamp(value, lo, hi);
}

int parse_tonemap(std::string_view raw, int fallback) noexcept {
    const std::string v = lower_ascii(trim(raw));
    if (v == "1" || v == "aces") return 1;
    if (v == "0" || v == "timothy" || v == "lottes" || v == "timothylottes") return 0;
    return fallback;
}

bool parse_hdr_ini(const std::filesystem::path &path, HdrPostConfiguration &config) {
    if (path.empty()) return false;
    std::ifstream input(path);
    if (!input) return false;
    bool in_section = false;
    bool found_section = false;
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::size_t comment = line.find_first_of(";#");
        if (comment != std::string::npos) line.resize(comment);
        const std::string cleaned = trim(line);
        if (cleaned.empty()) continue;
        if (cleaned.front() == '[' && cleaned.back() == ']') {
            const std::string sec = lower_ascii(trim(std::string_view(cleaned).substr(1, cleaned.size() - 2)));
            in_section = (sec == "simulatehdr" || sec == "simulate hdr");
            if (in_section) found_section = true;
            continue;
        }
        if (!in_section) continue;
        const std::size_t eq = cleaned.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = lower_ascii(trim(std::string_view(cleaned).substr(0, eq)));
        const std::string_view val = std::string_view(cleaned).substr(eq + 1);
        if (key == "enabled") config.enabled = parse_bool(val, config.enabled);
        else if (key == "tonemap") config.tonemap = parse_tonemap(val, config.tonemap);
        else if (key == "exposurebias") config.exposure_bias = parse_float(val, config.exposure_bias, 0.05f, 8.0f);
        else if (key == "hdrpower") config.hdr_power = parse_float(val, config.hdr_power, 0.05f, 8.0f);
        else if (key == "gammain") config.gamma_in = parse_float(val, config.gamma_in, 0.5f, 4.0f);
        else if (key == "gammaout") config.gamma_out = parse_float(val, config.gamma_out, 0.1f, 4.0f);
        else if (key == "bloomopacity") config.bloom_opacity = parse_float(val, config.bloom_opacity, 0.0f, 4.0f);
        else if (key == "bloomintensity") config.bloom_intensity = parse_float(val, config.bloom_intensity, 0.0f, 4.0f);
        else if (key == "bloomsensitivity") config.bloom_sensitivity = parse_float(val, config.bloom_sensitivity, 0.05f, 8.0f);
        else if (key == "bloomthreshold") config.bloom_threshold = parse_float(val, config.bloom_threshold, 0.0f, 4.0f);
        else if (key == "bloomsaturation") config.bloom_saturation = parse_float(val, config.bloom_saturation, 0.0f, 4.0f);
        else if (key == "ditheramount") config.dither_amount = parse_float(val, config.dither_amount, 0.0f, 0.25f);
        else if (key == "saturate") config.saturate = parse_float(val, config.saturate, 0.0f, 4.0f);
        else if (key == "contrast") config.contrast = parse_float(val, config.contrast, 0.1f, 4.0f);
        else if (key == "blursigma") config.blur_sigma = parse_float(val, config.blur_sigma, 0.25f, 8.0f);
    }
    return found_section;
}

} // namespace

void hdr_post_configure(const std::filesystem::path &ini_path) noexcept {
    HdrPostConfiguration next{};
    try {
        if (!parse_hdr_ini(ini_path, next) && !ini_path.empty()) {
            const auto sibling = ini_path.parent_path() / "ProperShaders.ini";
            if (sibling != ini_path)
                (void)parse_hdr_ini(sibling, next);
        }
    } catch (...) {
        next = {};
    }
    std::lock_guard<std::mutex> guard(hdr_mutex());
    hdr_state() = next;
}

bool hdr_post_enabled() noexcept {
    std::lock_guard<std::mutex> guard(hdr_mutex());
    return hdr_state().enabled;
}

HdrPostConfiguration hdr_post_configuration() noexcept {
    std::lock_guard<std::mutex> guard(hdr_mutex());
    return hdr_state();
}

} // namespace vcs
