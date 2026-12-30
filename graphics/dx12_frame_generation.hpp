#pragma once

namespace vcs {

enum class Dx12FrameProvider { Off, Dlss, XeSS };

// Driver discovery alone does not guarantee that a device can open a context.
// Probe NGX only on demand, before committing the swap chain to a provider.
template<class TryDlss>
Dx12FrameProvider dx12_frame_provider(bool requested, bool dlss_supported, bool xess_available,
                                      TryDlss try_dlss) {
    if (!requested) return Dx12FrameProvider::Off;
    if (dlss_supported && try_dlss()) return Dx12FrameProvider::Dlss;
    return xess_available ? Dx12FrameProvider::XeSS : Dx12FrameProvider::Off;
}

} // namespace vcs
