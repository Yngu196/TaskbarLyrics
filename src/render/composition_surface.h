// SPDX-License-Identifier: Apache-2.0
// composition_surface.h - 任务栏子窗口的 DirectComposition 绘制表面
//
// 嵌入窗口不再使用 UpdateLayeredWindow（它要求顶层窗口）。这里用
// DXGI 交换链 + DirectComposition 把 D2D 内容作为透明视觉提交到任务栏。
#pragma once

#include <windows.h>
#include <d2d1.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dcomp.h>

#include <wrl/client.h>

namespace moekoe {

class CompositionSurface {
public:
    CompositionSurface() = default;
    ~CompositionSurface();

    CompositionSurface(const CompositionSurface&) = delete;
    CompositionSurface& operator=(const CompositionSurface&) = delete;

    bool Initialize(ID2D1Factory* d2dFactory, HWND hwnd, UINT width, UINT height);
    bool Recreate(UINT width, UINT height);
    ID2D1RenderTarget* RenderTarget() const { return renderTarget_.Get(); }
    bool Present();
    void Release();

private:
    bool EnsureBackBuffer();

    HWND hwnd_{nullptr};
    UINT width_{1};
    UINT height_{1};
    ID2D1Factory* d2dFactory_{nullptr}; // 由 TaskbarRenderer 持有，非所有权
    Microsoft::WRL::ComPtr<ID3D11Device> d3dDevice_;
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain_;
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> renderTarget_;
    Microsoft::WRL::ComPtr<IDCompositionDevice> dcompDevice_;
    Microsoft::WRL::ComPtr<IDCompositionTarget> dcompTarget_;
    Microsoft::WRL::ComPtr<IDCompositionVisual> dcompVisual_;
};

} // namespace moekoe
