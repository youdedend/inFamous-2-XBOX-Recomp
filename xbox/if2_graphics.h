// if2_graphics.h -- UI-only D3D12 presentation for the Round 1 shell.
// This is deliberately independent of ps3recomp and the game runtime.
#pragma once

#include <cstdint>
#include <string>

namespace xbox::if2 {

class Graphics {
public:
    Graphics() = default;
    ~Graphics();
    Graphics(const Graphics&) = delete;
    Graphics& operator=(const Graphics&) = delete;

    bool Initialize(void* coreWindow, uint32_t width, uint32_t height,
                    std::string& error);
    void Shutdown() noexcept;
    void Handles(void** device, void** queue, void** swapChain) const noexcept;
    uint32_t Width() const noexcept { return width_; }
    uint32_t Height() const noexcept { return height_; }

private:
    struct State;
    State* state_ = nullptr;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
};

} // namespace xbox::if2
