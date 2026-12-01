// SPDX-License-Identifier: Apache-2.0
// composition_surface.cpp - DirectComposition 透明绘制表面实现
#include "render/composition_surface.h"

#include "util/logger.h"

#include <algorithm>
#include <iterator>

namespace moekoe {
namespace {

constexpr DXGI_FORMAT kPixelFormat = DXGI_FORMAT_B8G8R8A8_UNORM;

} // namespace

CompositionSurface::~CompositionSurface() {
    Release();
}

void CompositionSurface::Release() {
    // renderTarget_ 必须最先释放：它持有 swapChain_ 后台缓冲的引用。
    renderTarget_.Reset();
    if (dcompVisual_) dcompVisual_->SetContent(static_cast<IUnknown*>(nullptr));
    dcompVisual_.Reset();
    dcompTarget_.Reset();
    dcompDevice_.Reset();
    swapChain_.Reset();
    dxgiDevice_.Reset();
    d3dDevice_.Reset();
    d2dFactory_ = nullptr;
    hwnd_ = nullptr;
}

bool CompositionSurface::Initialize(ID2D1Factory* d2dFactory, HWND hwnd,
                                    UINT width, UINT height) {
    Release();
    if (!d2dFactory || !hwnd) return false;

    d2dFactory_ = d2dFactory;
    hwnd_ = hwnd;
    width_ = std::max<UINT>(1, width);
    height_ = std::max<UINT>(1, height);

    constexpr D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                            D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_1};
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_SINGLETHREADED;
    D3D_FEATURE_LEVEL actual = D3D_FEATURE_LEVEL_9_1;
    HRESULT hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                     levels, static_cast<UINT>(std::size(levels)),
                                     D3D11_SDK_VERSION, d3dDevice_.GetAddressOf(),
                                     &actual, nullptr);
    if (FAILED(hr)) {
        hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
                                 levels, static_cast<UINT>(std::size(levels)),
                                 D3D11_SDK_VERSION, d3dDevice_.GetAddressOf(),
                                 &actual, nullptr);
    }
    if (FAILED(hr)) {
        LogError("[COMPOSITION] D3D11CreateDevice failed: 0x%08X\n", hr);
        Release();
        return false;
    }

    hr = d3dDevice_.As(&dxgiDevice_);
    if (FAILED(hr)) {
        LogError("[COMPOSITION] QueryInterface IDXGIDevice failed: 0x%08X\n", hr);
        Release();
        return false;
    }

    hr = ::DCompositionCreateDevice(dxgiDevice_.Get(), IID_PPV_ARGS(&dcompDevice_));
    if (FAILED(hr)) {
        LogError("[COMPOSITION] DCompositionCreateDevice failed: 0x%08X\n", hr);
        Release();
        return false;
    }
    hr = dcompDevice_->CreateTargetForHwnd(hwnd_, TRUE, dcompTarget_.GetAddressOf());
    if (FAILED(hr)) {
        LogError("[COMPOSITION] CreateTargetForHwnd failed: 0x%08X\n", hr);
        Release();
        return false;
    }
    hr = dcompDevice_->CreateVisual(dcompVisual_.GetAddressOf());
    if (FAILED(hr)) {
        LogError("[COMPOSITION] CreateVisual failed: 0x%08X\n", hr);
        Release();
        return false;
    }
    hr = dcompTarget_->SetRoot(dcompVisual_.Get());
    if (FAILED(hr)) {
        LogError("[COMPOSITION] SetRoot failed: 0x%08X\n", hr);
        Release();
        return false;
    }

    return EnsureBackBuffer();
}

bool CompositionSurface::Recreate(UINT width, UINT height) {
    if (!hwnd_ || !d2dFactory_) return false;
    width_ = std::max<UINT>(1, width);
    height_ = std::max<UINT>(1, height);
    renderTarget_.Reset();
    swapChain_.Reset();
    dcompVisual_->SetContent(static_cast<IUnknown*>(nullptr));
    return EnsureBackBuffer();
}

bool CompositionSurface::EnsureBackBuffer() {
    if (!dxgiDevice_ || !d2dFactory_ || !dcompVisual_) return false;

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width_;
    desc.Height = height_;
    desc.Format = kPixelFormat;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

    HRESULT hr = S_OK;
    if (swapChain_) {
        hr = swapChain_->ResizeBuffers(2, width_, height_, kPixelFormat, 0);
    } else {
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        hr = dxgiDevice_->GetAdapter(adapter.GetAddressOf());
        if (SUCCEEDED(hr)) {
            Microsoft::WRL::ComPtr<IDXGIFactory2> factory;
            hr = adapter->GetParent(IID_PPV_ARGS(&factory));
            if (SUCCEEDED(hr)) {
                hr = factory->CreateSwapChainForComposition(dxgiDevice_.Get(), &desc,
                                                            nullptr, swapChain_.GetAddressOf());
            }
        }
    }
    if (FAILED(hr)) {
        LogError("[COMPOSITION] swap chain failed: 0x%08X\n", hr);
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGISurface> surface;
    hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&surface));
    if (FAILED(hr)) {
        LogError("[COMPOSITION] GetBuffer failed: 0x%08X\n", hr);
        return false;
    }

    const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(kPixelFormat, D2D1_ALPHA_MODE_PREMULTIPLIED));
    hr = d2dFactory_->CreateDxgiSurfaceRenderTarget(surface.Get(), props,
                                                   renderTarget_.GetAddressOf());
    if (FAILED(hr)) {
        LogError("[COMPOSITION] CreateDxgiSurfaceRenderTarget failed: 0x%08X\n", hr);
        return false;
    }
    renderTarget_->SetDpi(96.0f, 96.0f);

    dcompVisual_->SetContent(swapChain_.Get());
    dcompDevice_->Commit();
    return true;
}

bool CompositionSurface::Present() {
    if (!swapChain_ || !dcompDevice_) return false;
    const HRESULT hr = swapChain_->Present(1, 0);
    if (FAILED(hr)) {
        LogError("[COMPOSITION] Present failed: 0x%08X\n", hr);
        return false;
    }
    return SUCCEEDED(dcompDevice_->Commit());
}

} // namespace moekoe
