// SPDX-License-Identifier: Apache-2.0
// color_picker.cpp - D2D 颜色选择器弹窗实现

#include "ui/color_picker.h"
#include "ui/settings_draw_utils.h"
#include "util/string_utils.h"

#include <algorithm>
#include <cmath>
#include <vector>
#include <windowsx.h>
#include <wrl/client.h>

namespace moekoe {

using namespace Microsoft::WRL;

// 预设色板：8 个常用颜色（含频谱默认米白、主题强调色等）
static const std::vector<D2D1_COLOR_F>& GetPresetColors() {
    static const std::vector<D2D1_COLOR_F> presets = {
        D2D1::ColorF(0.702f, 0.533f, 1.000f),  // 淡紫 #B388FF（频谱默认）
        D2D1::ColorF(0.000f, 0.471f, 0.831f),  // 经典蓝 #0078D4
        D2D1::ColorF(0.545f, 0.361f, 0.965f),  // 紫色 #8B5CF6
        D2D1::ColorF(0.063f, 0.725f, 0.506f),  // 薄荷绿 #10B981
        D2D1::ColorF(0.925f, 0.282f, 0.600f),  // 玫瑰粉 #EC4899
        D2D1::ColorF(0.937f, 0.267f, 0.267f),  // 红色 #EF4444
        D2D1::ColorF(0.961f, 0.620f, 0.043f),  // 橙色 #F59E0B
        D2D1::ColorF(0.294f, 0.333f, 0.388f),  // 深灰 #4B5563
    };
    return presets;
}

// ═══════════════════════════════════════════════════════════════════
// 生命周期
// ═══════════════════════════════════════════════════════════════════

void ColorPickerPopup::Activate(HWND hwnd, const D2D1_COLOR_F& initialColor, int titleBarHeight, float dpiScale) {
    // 从当前 RGB 颜色计算 HSL，确保弹窗初始状态与当前颜色一致
    RGBToHSL(initialColor, hue_, sat_, lum_);

    // 计算弹窗位置（DIP 坐标）：在窗口右侧偏上
    // GetClientRect 返回物理像素，需要转换为 DIP
    RECT clientRc;
    GetClientRect(hwnd, &clientRc);
    const int clientW = static_cast<int>(clientRc.right / dpiScale);
    const int popupW = 224;
    const int popupH = 290;
    int popupX = clientW - popupW - 8;
    int popupY = titleBarHeight + 16;

    popupRect_ = {popupX, popupY, popupX + popupW, popupY + popupH};

    // 色板网格区域（左侧 180x180）
    const int gridPad = 8;
    gridRect_ = {popupX + gridPad, popupY + gridPad,
                 popupX + gridPad + 180, popupY + gridPad + 180};

    // 亮度条区域（色板右侧）
    const int barW = 18;
    const int barPadX = 4;
    barRect_ = {gridRect_.right + barPadX, gridRect_.top,
                gridRect_.right + barPadX + barW, gridRect_.bottom};

    // 预览色块（色板下方）
    previewRect_ = {gridRect_.left, gridRect_.bottom + 6,
                    gridRect_.left + 40, gridRect_.bottom + 28};

    // "确定"按钮位置（Draw() 中计算后写入，此处给占位值）
    confirmRect_ = {};

    // 预设色板区域（确认按钮下方）
    const int presetY = popupY + 252;
    const int swatchSize = 22;
    const int swatchGap = 4;
    const int numPresets = 8;
    const int presetTotalW = numPresets * swatchSize + (numPresets - 1) * swatchGap;
    const int presetStartX = popupX + (popupW - presetTotalW) / 2;
    presetRect_ = {presetStartX, presetY, presetStartX + presetTotalW, presetY + swatchSize};
    presetSwatchRects_.clear();
    for (int i = 0; i < numPresets; ++i) {
        int sx = presetStartX + i * (swatchSize + swatchGap);
        presetSwatchRects_.push_back({sx, presetY, sx + swatchSize, presetY + swatchSize});
    }

    active_ = true;
    SetCapture(hwnd);
    InvalidateRect(hwnd, nullptr, FALSE);
}

void ColorPickerPopup::Deactivate(HWND hwnd) {
    active_ = false;
    // 释放位图缓存：关闭后不再需要（占位约 130KB，且绑定已可能失效的渲染目标）
    gridBitmap_.Reset();
    gridRt_ = nullptr;
    gridLum_ = -1.0f;
    barBitmap_.Reset();
    barRt_ = nullptr;
    barHue_ = -1.0f;
    barSat_ = -1.0f;
    ReleaseCapture();
    InvalidateRect(hwnd, nullptr, FALSE);
}

// ═══════════════════════════════════════════════════════════════════
// 输入事件
// ═══════════════════════════════════════════════════════════════════

ColorPickerPopup::ActionResult ColorPickerPopup::HandleMouseDown(int x, int y,
                                                                 D2D1_COLOR_F* newColor,
                                                                 std::string* newHex) {
    if (!active_) return ActionResult::None;

    // 检查确认按钮
    if (PtInRect(&confirmRect_, {x, y})) {
        *newColor = HSLToRGB(hue_, sat_, lum_);
        *newHex = ColorFToHex(*newColor);
        return ActionResult::Confirmed;
    }

    // 检查色板网格
    if (PtInRect(&gridRect_, {x, y})) {
        const int gw = gridRect_.right - gridRect_.left;
        const int gh = gridRect_.bottom - gridRect_.top;
        float nx = std::clamp(static_cast<float>(x - gridRect_.left) / gw, 0.0f, 1.0f);
        float ny = std::clamp(static_cast<float>(y - gridRect_.top) / gh, 0.0f, 1.0f);
        hue_ = nx * 360.0f;
        sat_ = 1.0f - ny;
        return ActionResult::Handled;
    }

    // 检查亮度条
    if (PtInRect(&barRect_, {x, y})) {
        const int bh = barRect_.bottom - barRect_.top;
        float ny = std::clamp(static_cast<float>(y - barRect_.top) / bh, 0.0f, 1.0f);
        lum_ = 1.0f - ny;
        return ActionResult::Handled;
    }

    // 检查预设色板
    const auto& presets = GetPresetColors();
    for (size_t i = 0; i < presetSwatchRects_.size() && i < presets.size(); ++i) {
        if (PtInRect(&presetSwatchRects_[i], {x, y})) {
            RGBToHSL(presets[i], hue_, sat_, lum_);
            return ActionResult::Handled;
        }
    }

    // 检查是否在弹窗内（但在交互区域外）→ 不处理
    if (PtInRect(&popupRect_, {x, y})) {
        return ActionResult::Handled;  // 消费但不做任何事，防止穿透到下层控件
    }

    // 弹窗外点击 → 取消
    return ActionResult::Cancelled;
}

void ColorPickerPopup::HandleMouseMove(int x, int y, bool leftButtonDown) {
    if (!active_ || !leftButtonDown) return;

    // 色板网格拖动
    if (PtInRect(&gridRect_, {x, y})) {
        const int gw = gridRect_.right - gridRect_.left;
        const int gh = gridRect_.bottom - gridRect_.top;
        float nx = std::clamp(static_cast<float>(x - gridRect_.left) / gw, 0.0f, 1.0f);
        float ny = std::clamp(static_cast<float>(y - gridRect_.top) / gh, 0.0f, 1.0f);
        hue_ = nx * 360.0f;
        sat_ = 1.0f - ny;
        return;
    }

    // 亮度条拖动
    if (PtInRect(&barRect_, {x, y})) {
        const int bh = barRect_.bottom - barRect_.top;
        float ny = std::clamp(static_cast<float>(y - barRect_.top) / bh, 0.0f, 1.0f);
        lum_ = 1.0f - ny;
        return;
    }
}

// ═══════════════════════════════════════════════════════════════════
// 绘制
// ═══════════════════════════════════════════════════════════════════

void ColorPickerPopup::Draw(ID2D1RenderTarget* rt,
                            bool isDarkMode,
                            const D2DThemeColors& theme,
                            IDWriteTextFormat* valueFmt,
                            IDWriteTextFormat* hintFmt,
                            ID2D1SolidColorBrush* textSecondaryBrush,
                            int scrollOffset) {
    if (!active_) return;

    // 弹窗背景（考虑滚动偏移）
    ComPtr<ID2D1SolidColorBrush> popupBg, popupBorder;
    D2D1_COLOR_F bgc = isDarkMode ? D2D1::ColorF(0.18f, 0.18f, 0.22f, 0.98f)
                                  : D2D1::ColorF(0.97f, 0.97f, 0.99f, 0.98f);
    rt->CreateSolidColorBrush(bgc, &popupBg);
    FillRoundedRect(rt, popupBg.Get(),
                    static_cast<float>(popupRect_.left),
                    static_cast<float>(popupRect_.top - scrollOffset),
                    static_cast<float>(popupRect_.right - popupRect_.left),
                    static_cast<float>(popupRect_.bottom - popupRect_.top), 6.f);

    rt->CreateSolidColorBrush(theme.border, &popupBorder);
    DrawRoundedRect(rt, popupBorder.Get(), 1.5f,
                    static_cast<float>(popupRect_.left),
                    static_cast<float>(popupRect_.top - scrollOffset),
                    static_cast<float>(popupRect_.right - popupRect_.left),
                    static_cast<float>(popupRect_.bottom - popupRect_.top), 6.f);

    // ── 绘制色板（Hue × Saturation 网格）──
    const int gw = gridRect_.right - gridRect_.left;
    const int gh = gridRect_.bottom - gridRect_.top;

    D2D1_BITMAP_PROPERTIES bmpProps = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    // 位图内容只依赖当前亮度：亮度不变且渲染目标未重建时直接复用缓存，
    // 避免拖动亮度条时每帧重建 180×180 像素缓冲
    if (!gridBitmap_ || gridRt_ != rt || gridLum_ != lum_) {
        gridBitmap_.Reset();
        D2D1_SIZE_U bmpSizeU = D2D1::SizeU(static_cast<UINT>(gw), static_cast<UINT>(gh));
        HRESULT hr = rt->CreateBitmap(bmpSizeU, bmpProps, gridBitmap_.GetAddressOf());
        if (SUCCEEDED(hr)) {
            std::vector<uint32_t> pixels(static_cast<size_t>(gw) * gh);
            for (int py = 0; py < gh; ++py) {
                float curSat = 1.0f - static_cast<float>(py) / static_cast<float>(gh - 1);
                for (int px = 0; px < gw; ++px) {
                    float curHue = 360.0f * static_cast<float>(px) / static_cast<float>(gw - 1);
                    D2D1_COLOR_F c = HSLToRGB(curHue, curSat, lum_);
                    uint8_t r = static_cast<uint8_t>(std::clamp(c.r * 255.0f, 0.0f, 255.0f));
                    uint8_t g = static_cast<uint8_t>(std::clamp(c.g * 255.0f, 0.0f, 255.0f));
                    uint8_t b = static_cast<uint8_t>(std::clamp(c.b * 255.0f, 0.0f, 255.0f));
                    pixels[static_cast<size_t>(py) * gw + px] = (0xFF << 24) | (r << 16) | (g << 8) | b;
                }
            }
            gridBitmap_->CopyFromMemory(nullptr, pixels.data(), gw * 4);
            gridRt_ = rt;
            gridLum_ = lum_;
        } else {
            gridRt_ = nullptr;
            gridLum_ = -1.0f;
        }
    }
    if (gridBitmap_) {
        float gridTop = static_cast<float>(gridRect_.top - scrollOffset);
        rt->DrawBitmap(gridBitmap_.Get(),
                       D2D1::RectF(static_cast<float>(gridRect_.left), gridTop,
                                   static_cast<float>(gridRect_.right),
                                   gridTop + static_cast<float>(gh)),
                       1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }

    // 色板光标十字
    int cx = static_cast<int>(hue_ / 360.0f * (gw - 1)) + gridRect_.left;
    int cy = static_cast<int>((1.0f - sat_) * (gh - 1)) + gridRect_.top - scrollOffset;

    ComPtr<ID2D1SolidColorBrush> cursorBr;
    D2D1_COLOR_F cursorClr = lum_ > 0.5f ? D2D1::ColorF(0, 0, 0, 0.9f)
                                          : D2D1::ColorF(1, 1, 1, 0.9f);
    rt->CreateSolidColorBrush(cursorClr, &cursorBr);
    float cx_f = static_cast<float>(cx);
    float cy_f = static_cast<float>(cy);
    rt->DrawLine(D2D1::Point2F(cx_f - 6, cy_f), D2D1::Point2F(cx_f + 6, cy_f),
                 cursorBr.Get(), 1.5f);
    rt->DrawLine(D2D1::Point2F(cx_f, cy_f - 6), D2D1::Point2F(cx_f, cy_f + 6),
                 cursorBr.Get(), 1.5f);
    rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx_f, cy_f), 4.5f, 4.5f),
                    cursorBr.Get(), 1.5f);

    // ── 绘制亮度条 ──
    const int bw = barRect_.right - barRect_.left;
    const int bh = barRect_.bottom - barRect_.top;
    // 位图内容只依赖当前色相+饱和度：不变时复用缓存
    if (!barBitmap_ || barRt_ != rt || barHue_ != hue_ || barSat_ != sat_) {
        barBitmap_.Reset();
        D2D1_SIZE_U barSizeU = D2D1::SizeU(static_cast<UINT>(bw), static_cast<UINT>(bh));
        HRESULT barHr = rt->CreateBitmap(barSizeU, bmpProps, barBitmap_.GetAddressOf());
        if (SUCCEEDED(barHr)) {
            std::vector<uint32_t> barPixels(static_cast<size_t>(bw) * bh);
            for (int py = 0; py < bh; ++py) {
                float curLum = 1.0f - static_cast<float>(py) / static_cast<float>(bh - 1);
                D2D1_COLOR_F c = HSLToRGB(hue_, sat_, curLum);
                uint8_t r = static_cast<uint8_t>(std::clamp(c.r * 255.0f, 0.0f, 255.0f));
                uint8_t g = static_cast<uint8_t>(std::clamp(c.g * 255.0f, 0.0f, 255.0f));
                uint8_t b = static_cast<uint8_t>(std::clamp(c.b * 255.0f, 0.0f, 255.0f));
                for (int px = 0; px < bw; ++px) {
                    barPixels[static_cast<size_t>(py) * bw + px] = (0xFF << 24) | (r << 16) | (g << 8) | b;
                }
            }
            barBitmap_->CopyFromMemory(nullptr, barPixels.data(), bw * 4);
            barRt_ = rt;
            barHue_ = hue_;
            barSat_ = sat_;
        } else {
            barRt_ = nullptr;
            barHue_ = -1.0f;
            barSat_ = -1.0f;
        }
    }
    if (barBitmap_) {
        float barTop = static_cast<float>(barRect_.top - scrollOffset);
        rt->DrawBitmap(barBitmap_.Get(),
                       D2D1::RectF(static_cast<float>(barRect_.left), barTop,
                                   static_cast<float>(barRect_.right),
                                   barTop + static_cast<float>(bh)),
                       1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    }

    // 亮度条边框
    float barTopF = static_cast<float>(barRect_.top - scrollOffset);
    DrawRoundedRect(rt, popupBorder.Get(), 1.0f,
                    static_cast<float>(barRect_.left), barTopF,
                    static_cast<float>(bw), static_cast<float>(bh), 6.f);

    // 亮度条滑块指示
    int barCy = static_cast<int>((1.0f - lum_) * (bh - 1)) + barRect_.top - scrollOffset;
    float barCy_f = static_cast<float>(barCy);
    float barRight = static_cast<float>(barRect_.right + 2);
    rt->DrawLine(D2D1::Point2F(barRight, barCy_f),
                 D2D1::Point2F(barRight + 6, barCy_f - 4),
                 cursorBr.Get(), 1.5f);
    rt->DrawLine(D2D1::Point2F(barRight, barCy_f),
                 D2D1::Point2F(barRight + 6, barCy_f + 4),
                 cursorBr.Get(), 1.5f);

    // ── 预览色块 ──
    D2D1_COLOR_F previewColor = HSLToRGB(hue_, sat_, lum_);
    ComPtr<ID2D1SolidColorBrush> prevBr, prevBorderBr;
    rt->CreateSolidColorBrush(previewColor, &prevBr);
    float prevTop = static_cast<float>(previewRect_.top - scrollOffset);
    FillRoundedRect(rt, prevBr.Get(),
                    static_cast<float>(previewRect_.left), prevTop,
                    static_cast<float>(previewRect_.right - previewRect_.left),
                    static_cast<float>(previewRect_.bottom - previewRect_.top), 6.f);
    rt->CreateSolidColorBrush(theme.border, &prevBorderBr);
    DrawRoundedRect(rt, prevBorderBr.Get(), 1.0f,
                    static_cast<float>(previewRect_.left), prevTop,
                    static_cast<float>(previewRect_.right - previewRect_.left),
                    static_cast<float>(previewRect_.bottom - previewRect_.top), 6.f);

    // ── Hex 文本 ──
    std::string hexStr = ColorFToHex(previewColor);
    std::wstring wHex = Utf8ToWide(hexStr);
    float hexX = static_cast<float>(previewRect_.right + 8);
    float hexY = static_cast<float>(previewRect_.top - scrollOffset + 4);
    DrawTextLine(rt, valueFmt, textSecondaryBrush,
                 wHex.c_str(), hexX, hexY, 80.f);

    // ── "确定"按钮 ──
    const float btnW = 56.f, btnH = 24.f;
    const float btnX = hexX;
    const float btnY = static_cast<float>(previewRect_.bottom - scrollOffset + 6);
    ComPtr<ID2D1SolidColorBrush> confirmBg, confirmTxt;
    rt->CreateSolidColorBrush(theme.accent, &confirmBg);
    FillRoundedRect(rt, confirmBg.Get(), btnX, btnY, btnW, btnH, 6.f);
    rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &confirmTxt);
    const wchar_t* okText = L"确定";
    DrawTextLine(rt, hintFmt, confirmTxt.Get(), okText, btnX + 12.f, btnY + 3.f, 36.f);

    // 存储确认按钮区域供 HitTest 使用
    confirmRect_ = {static_cast<int>(btnX), static_cast<int>(btnY + scrollOffset),
                    static_cast<int>(btnX + btnW), static_cast<int>(btnY + scrollOffset + btnH)};

    // ── 预设色板 ──
    const auto& presets = GetPresetColors();
    ComPtr<ID2D1SolidColorBrush> swatchBr, swatchBorderBr;
    // 边框使用半透明灰色，确保在亮/暗背景下均可见
    rt->CreateSolidColorBrush(D2D1::ColorF(0.5f, 0.5f, 0.5f, 0.6f), &swatchBorderBr);
    D2D1_COLOR_F currentColor = HSLToRGB(hue_, sat_, lum_);
    for (size_t i = 0; i < presetSwatchRects_.size() && i < presets.size(); ++i) {
        const RECT& r = presetSwatchRects_[i];
        float sx = static_cast<float>(r.left);
        float sy = static_cast<float>(r.top - scrollOffset);
        float sw = static_cast<float>(r.right - r.left);
        float sh = static_cast<float>(r.bottom - r.top);

        rt->CreateSolidColorBrush(presets[i], &swatchBr);
        FillRoundedRect(rt, swatchBr.Get(), sx, sy, sw, sh, 4.f);

        // 当前选中颜色匹配时，绘制高亮边框
        bool isCurrent = (std::abs(presets[i].r - currentColor.r) < 0.01f &&
                          std::abs(presets[i].g - currentColor.g) < 0.01f &&
                          std::abs(presets[i].b - currentColor.b) < 0.01f);
        if (isCurrent) {
            ComPtr<ID2D1SolidColorBrush> selBr;
            rt->CreateSolidColorBrush(theme.accent, &selBr);
            DrawRoundedRect(rt, selBr.Get(), 2.0f, sx, sy, sw, sh, 4.f);
        } else {
            DrawRoundedRect(rt, swatchBorderBr.Get(), 1.0f, sx, sy, sw, sh, 4.f);
        }
    }
}

} // namespace moekoe
