#include "graphics_settings.hpp"
#include "ge_gpu_backend.hpp"
#include "vcs_runtime_log.hpp"
#include <sstream>
#include "psprecomp/runtime.hpp"
#include <iostream>

namespace vcs {
bool apply_live_graphics_settings(psprecomp::Runtime &rt, const GraphicsSettings &settings, std::string &error) {
    if (!validate_graphics_settings(settings, error)) return false;
    const auto previous = vcs_configuration();
    const auto next = graphics_configuration(previous, settings);
    const auto &old_display = previous.display;
    const auto &new_display = next.display;
    const bool same_output = old_display.fullscreen == new_display.fullscreen &&
        old_display.resolution_mode == new_display.resolution_mode &&
        old_display.custom_width == new_display.custom_width &&
        old_display.custom_height == new_display.custom_height;
    const bool same_resources = same_output && previous.texture_replacements == next.texture_replacements;
    if (same_resources && previous.rendering == next.rendering) {
        if (!save_graphics_settings(next.source_path, settings, error)) return false;
        publish_graphics_configuration(next);
        runtime_log_line("[graphics-apply] success; live settings updated without restarting the renderer");
        return true;
    }
    std::ostringstream requested;
    requested << "[graphics-apply] resolution=" << internal_resolution_mode_name(settings.rendering.internal_resolution_mode)
              << " scale=" << settings.rendering.internal_scale << " fps=" << settings.frame_rate
              << " counter=" << settings.show_fps << " hd=" << settings.hd_textures
              << " far_clip=" << settings.distance.world << " lod=" << settings.distance.lod
              << " frame_generation=" << settings.rendering.frame_generation;
    runtime_log_line(requested.str());
    auto unchanged_renderer = previous.rendering;
    unchanged_renderer.frame_generation = next.rendering.frame_generation;
    const bool live_frame_generation = next.rendering.backend == RenderingBackend::Vulkan ||
        (next.rendering.backend == RenderingBackend::DirectX12 && next.rendering.dx12_ge_color &&
         !next.rendering.dx12_window_copy);
    if (live_frame_generation && same_resources &&
        previous.rendering.frame_generation != next.rendering.frame_generation &&
        unchanged_renderer == next.rendering) {
        // Keep the texture cache and upscaler live when only interpolation changes.
        if (!ge_gpu_backend_set_frame_generation(next.rendering.frame_generation, error)) {
            runtime_log_line("[graphics-apply] failed: " + error);
            return false;
        }
        if (!save_graphics_settings(next.source_path, settings, error)) {
            std::string recovery;
            if (!ge_gpu_backend_set_frame_generation(previous.rendering.frame_generation, recovery))
                error += "; " + recovery;
            runtime_log_line("[graphics-apply] failed: " + error);
            return false;
        }
        publish_graphics_configuration(next);
        runtime_log_line("[graphics-apply] success; frame generation updated without restarting the renderer");
        return true;
    }
    const bool backend_reconfigurable =
        (previous.rendering.backend == RenderingBackend::DirectX12 &&
         next.rendering.backend == RenderingBackend::DirectX12 &&
         previous.rendering.dx12_ge_color == next.rendering.dx12_ge_color &&
         previous.rendering.dx12_window_copy == next.rendering.dx12_window_copy) ||
        (previous.rendering.backend == RenderingBackend::Vulkan &&
         next.rendering.backend == RenderingBackend::Vulkan);
    if (same_resources && backend_reconfigurable) {
        publish_graphics_configuration(next);
        std::string reconfig_error;
        if (ge_gpu_backend_reconfigure(reconfig_error)) {
            const auto report = ge_gpu_backend_report();
            const bool dlss_ok = next.rendering.dlss == DlssQuality::Off ||
                previous.rendering.dlss == next.rendering.dlss || report.dlss_available;
            const bool fg_ok = !next.rendering.frame_generation ||
                previous.rendering.frame_generation == next.rendering.frame_generation ||
                report.frame_generation_available;
            const bool fsr_ok = next.rendering.fsr_temporal == Fsr1Quality::Off ||
                previous.rendering.fsr_temporal == next.rendering.fsr_temporal ||
                report.fsr_temporal_available;
            if (dlss_ok && fg_ok && fsr_ok && save_graphics_settings(next.source_path, settings, error)) {
                runtime_log_line("[graphics-apply] success; live renderer reconfigured keeping texture cache");
                std::cerr << "[graphics] reconfigured live fps=" << settings.frame_rate
                          << " world=" << settings.distance.world << " lod=" << settings.distance.lod << "\n";
                return true;
            }
            if (error.empty()) {
                if (!dlss_ok) error = "O DLSS não inicializou no adaptador selecionado.";
                else if (!fg_ok) error = "A geração de quadros não inicializou no adaptador selecionado.";
                else if (!fsr_ok) error = "O FSR temporal não inicializou no adaptador selecionado.";
            }
            runtime_log_line("[graphics-apply] live reconfigure rolled back: " + error);
            publish_graphics_configuration(previous);
            std::string rollback_error;
            if (ge_gpu_backend_reconfigure(rollback_error)) return false;
            error += "; live rollback fell back to restart: " + rollback_error;
        } else if (!reconfig_error.empty()) {
            runtime_log_line("[graphics-apply] live reconfigure unavailable, restarting: " + reconfig_error);
        }
        publish_graphics_configuration(previous);
    }
    // The GE worker was drained above; shutdown waits for GPU fences.
    shutdown_ge_gpu_backend();
    publish_graphics_configuration(next);
    bool ready = initialize_ge_gpu_backend(error);
    const auto report = ge_gpu_backend_report();
    if (ready && next.rendering.backend == RenderingBackend::DirectX12 && next.rendering.dx12_window_copy &&
        report.active != GeGpuBackendKind::DirectX12) {
        error = "A cópia assíncrona requer o renderizador nativo DirectX 12.";
        ready = false;
    }
    const bool backend_changed = previous.rendering.backend != next.rendering.backend;
    if (ready && (backend_changed || previous.rendering.dlss != next.rendering.dlss) &&
        next.rendering.dlss != DlssQuality::Off && !report.dlss_available) {
        if (error.empty()) error = "O DLSS não inicializou no adaptador selecionado.";
        ready = false;
    }
    if (ready && (backend_changed || previous.rendering.frame_generation != next.rendering.frame_generation) &&
        next.rendering.frame_generation && !report.frame_generation_available) {
        if (error.empty()) error = "A geração de quadros não inicializou no adaptador selecionado.";
        ready = false;
    }
    if (ready && (backend_changed || previous.rendering.fsr_temporal != next.rendering.fsr_temporal) &&
        next.rendering.fsr_temporal != Fsr1Quality::Off && !report.fsr_temporal_available) {
        error = "O FSR temporal não inicializou no adaptador selecionado.";
        ready = false;
    }
    if (ready && save_graphics_settings(next.source_path, settings, error)) {
        runtime_log_line("[graphics-apply] success; " + ge_gpu_backend_report().message);
        std::cerr << "[graphics] applied fps=" << settings.frame_rate
                  << " world=" << settings.distance.world << " lod=" << settings.distance.lod << "\n";
        return true;
    }
    runtime_log_line("[graphics-apply] failed: " + error);
    shutdown_ge_gpu_backend();
    publish_graphics_configuration(previous);
    std::string rollback_error;
    if (!initialize_ge_gpu_backend(rollback_error)) {
        error += "; renderer recovery failed: " + rollback_error;
        rt.stop(error);
    }
    return false;

}
} // namespace vcs
