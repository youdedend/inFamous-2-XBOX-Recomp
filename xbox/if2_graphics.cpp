#include "if2_graphics.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdio>
#include <new>

namespace xbox::if2 {

struct Graphics::State {
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    IDXGISwapChain3* swap = nullptr;
};

namespace {
template <class T>
void Release(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}
void SetError(std::string& error, const char* step, HRESULT hr) {
    char text[192];
    std::snprintf(text, sizeof text, "%s failed (0x%08lX)", step,
                  (unsigned long)hr);
    error = text;
}
} // namespace

Graphics::~Graphics() { Shutdown(); }

bool Graphics::Initialize(void* coreWindow, uint32_t width, uint32_t height,
                          std::string& error) {
    error.clear();
    if (state_) { error = "graphics already initialized"; return false; }
    if (!coreWindow || width == 0 || height == 0) {
        error = "CoreWindow and a nonzero swap-chain size are required";
        return false;
    }
    State* s = new (std::nothrow) State();
    if (!s) { error = "graphics state allocation failed"; return false; }
    state_ = s;
    width_ = width;
    height_ = height;

    HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0,
                                   IID_PPV_ARGS(&s->device));
    if (FAILED(hr)) { SetError(error, "D3D12CreateDevice", hr); Shutdown(); return false; }

    D3D12_COMMAND_QUEUE_DESC queue{};
    queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    queue.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    hr = s->device->CreateCommandQueue(&queue, IID_PPV_ARGS(&s->queue));
    if (FAILED(hr)) { SetError(error, "CreateCommandQueue", hr); Shutdown(); return false; }

    IDXGIFactory4* factory = nullptr;
    hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) { SetError(error, "CreateDXGIFactory2", hr); Shutdown(); return false; }

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    IDXGISwapChain1* swap1 = nullptr;
    hr = factory->CreateSwapChainForCoreWindow(
        s->queue, static_cast<IUnknown*>(coreWindow), &desc, nullptr, &swap1);
    factory->Release();
    if (FAILED(hr)) { SetError(error, "CreateSwapChainForCoreWindow", hr); Shutdown(); return false; }
    hr = swap1->QueryInterface(IID_PPV_ARGS(&s->swap));
    swap1->Release();
    if (FAILED(hr)) { SetError(error, "IDXGISwapChain3 query", hr); Shutdown(); return false; }
    return true;
}

void Graphics::Shutdown() noexcept {
    if (!state_) return;
    State* s = state_;
    state_ = nullptr;
    Release(s->swap);
    Release(s->queue);
    Release(s->device);
    delete s;
    width_ = height_ = 0;
}

void Graphics::Handles(void** device, void** queue, void** swapChain) const noexcept {
    if (!state_) return;
    if (device) *device = state_->device;
    if (queue) *queue = state_->queue;
    if (swapChain) *swapChain = state_->swap;
}

} // namespace xbox::if2
#else
// Host syntax checks do not need a graphics implementation.
namespace xbox::if2 {
struct Graphics::State {};
Graphics::~Graphics() = default;
bool Graphics::Initialize(void*, uint32_t, uint32_t, std::string& error) {
    error = "D3D12 is available only in the Windows UWP build";
    return false;
}
void Graphics::Shutdown() noexcept {}
void Graphics::Handles(void**, void**, void**) const noexcept {}
} // namespace xbox::if2
#endif
