#pragma once

#include <memory>
#include <string>

struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;

namespace vcs {

struct Dx12FsrFrame {
    ID3D12Resource *color;
    ID3D12Resource *depth;
    ID3D12Resource *motion;
    ID3D12Resource *output;
    unsigned width;
    unsigned height;
    unsigned output_width;
    unsigned output_height;
    float jitter_x;
    float jitter_y;
    float milliseconds;
    float near_plane;
    float far_plane;
    float vertical_fov;
    bool reset;
};

class Dx12Fsr {
public:
    Dx12Fsr();
    ~Dx12Fsr();
    Dx12Fsr(Dx12Fsr &&) noexcept;
    Dx12Fsr &operator=(Dx12Fsr &&) noexcept;

    bool load(ID3D12Device *device);
    bool initialize(ID3D12Device *device, unsigned width, unsigned height,
                    unsigned output_width, unsigned output_height, std::string &error);
    bool evaluate(ID3D12GraphicsCommandList *command, const Dx12FsrFrame &frame,
                  std::string &error);
    const char *version() const noexcept;

private:
    struct Context;
    std::unique_ptr<Context> context_;
};

} // namespace vcs
