// SPDX-License-Identifier: Apache-2.0
// d2d_settings_window.h - Direct2D 原生自绘设置界面（Settings 2.0）
//
// 职责:
//   - 使用 Direct2D + DirectWrite 绘制现代化设置界面（左导航 + 右内容）
//   - 设置变更实时应用（无需手动保存）
//   - 颜色选择器弹窗已拆分至 color_picker.h/.cpp
//
#pragma once

#include "ui/color_picker.h"
#include "ui/font_picker.h"
#include "ui/nav_view.h"
#include "ui/settings_page.h"
#include "config/config.h"

#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <windows.h>

namespace moekoe {

// ThemeColors 别名：与 color_picker.h 中的 D2DThemeColors 类型保持一致
using ThemeColors = D2DThemeColors;

class D2DSettingsWindow {
public:
    using ConfigChangedCallback = std::function<void(const Config&)>;
    using ExportActionCallback = std::function<void(const std::string& action)>;

    D2DSettingsWindow();
    ~D2DSettingsWindow();

    D2DSettingsWindow(const D2DSettingsWindow&) = delete;
    D2DSettingsWindow& operator=(const D2DSettingsWindow&) = delete;

    // 显示设置窗口（非模态）
    bool Show(HINSTANCE hInstance, HWND parent, const Config& currentConfig);

    // 注册回调
    void OnConfigChanged(ConfigChangedCallback cb) { onConfigChanged_ = std::move(cb); }
    void OnExportAction(ExportActionCallback cb) { onExportAction_ = std::move(cb); }

    // 关闭窗口
    void Close();

    // 窗口是否处于打开状态（主循环据此判断是否需要让出空闲内存回收）
    bool IsOpen() const;

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    // ═══════════════════════════════
    // D2D 初始化 / 清理
    // ═══════════════════════════════
    bool InitD2D();
    void ShutdownD2D();

    // ═══════════════════════════════
    // 标题栏绘制
    // ═══════════════════════════════
    void DrawTitleBar(ID2D1RenderTarget* rt);

    // 绘制 ComboBox 下拉列表（在裁剪区域外）
    void DrawComboBoxDropdown(ID2D1RenderTarget* rt, ui::ComboBox* combo);

    // ═══════════════════════════════
    // 鼠标滚轮
    // ═══════════════════════════════
    void OnMouseWheel(int delta);

    // 实时应用：从页面控件收集配置并回调通知主程序
    void ApplyChanges();

    // 从所有页面收集配置变更到指定 Config（不触发回调）
    void CollectAllChanges(Config& cfg);

    // 颜色选择器确认后，将颜色写回当前激活的 ColorRow 控件
    void UpdateActiveColorRow(const D2D1_COLOR_F& color, const std::string& hex);

    // 字体选择器确认后，将字体族写回目标 LabelRow 控件
    void UpdateActiveFontRow(const std::wstring& family);

    // 导出日志文件（IFileSaveDialog）
    void ExportLogFile();

    // 导出诊断信息（IFileSaveDialog）
    void ExportDiagnosticInfo();

    // 导出当前配置到文件
    void ExportCurrentConfig();

    // 从文件导入配置
    void ImportConfigFromFile();

    // 恢复默认配置
    void ResetConfigToDefaults();

    // ═══════════════════════════════
    // Settings 2.0 页面系统
    // ═══════════════════════════════

    void BuildPages(const Config& cfg);
    void ArrangeUI();
    void DrawV2();
    ui::UIElement* HitTestV2(int x, int y);
    void OnMouseDownV2(int x, int y);
    void ExecuteButtonAction(ui::Button* btn);
    void OnMouseMoveV2(int x, int y);
    void OnMouseUpV2(int x, int y);

    // 释放仅窗口存活期间需要的资源（幂等）：页面控件树、弹窗引用状态、D2D/DWrite 资源。
    // WM_DESTROY（含外部销毁路径）与 Close() 共用，确保关闭后内存完全回落。
    void ReleaseTransientResources();

    // ═══════════════════════════════
    // 窗口状态
    // ═══════════════════════════════

    HWND hwnd_{nullptr};
    HINSTANCE hInstance_{nullptr};
    HWND parentWnd_{nullptr};

    // D2D 资源
    Microsoft::WRL::ComPtr<ID2D1Factory>           d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget>   renderTarget_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> bgGradientBrush_;  // 窗口渐变背景画刷
    Microsoft::WRL::ComPtr<IDWriteFactory>          dwriteFactory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat>       titleFmt_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat>       labelFmt_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat>       valueFmt_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat>       sectionFmt_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat>       hintFmt_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat>       btnFmt_;

    // 预设画刷
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> bgBrush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> surfaceBrush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> borderBrush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> textBrush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> textSecondaryBrush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> accentBrush_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> accentHoverBrush_;

    Config currentConfig_;
    Config editedConfig_;
    ConfigChangedCallback onConfigChanged_;
    ExportActionCallback onExportAction_;

    // 标题栏按钮区域
    RECT titleBarRect_{};
    RECT closeBtnRect_{};
    RECT maxBtnRect_{};
    RECT minBtnRect_{};
    bool hoverClose_{false};
    bool hoverMax_{false};
    bool hoverMin_{false};
    bool isMaximized_{false};
    RECT restoreRect_{};

    // V2 滚动
    int v2ScrollOffset_{0};
    int v2ContentHeight_{0};
    int navWidthDp_{0};  // 当前导航宽度（DIP），ArrangeUI 按最大化状态计算，DrawV2 页脚绘制复用

    // 窗口尺寸基准值
    static constexpr int kWinWidthBase  = 960;
    static constexpr int kWinHeightBase = 720;
    static constexpr int kTitleBarHeight = 36;

    // 颜色选择器弹窗
    ColorPickerPopup colorPicker_;

    // 字体选择器弹窗（自绘，替代 ChooseFontW；仅字体族生效）
    FontPickerPopup fontPicker_;
    std::string fontPickerTargetId_;  // 打开弹窗的 LabelRow id（fontFamily / cardFontFamily）

    // DPI 缩放
    UINT  dpi_{96};
    float dpiScale_{1.0f};

    // 暗色模式检测
    bool isDarkMode_{false};

    // 颜色主题
    ThemeColors theme_;

    // 绘制上下文（传递给所有控件的暗色模式状态）
    ui::DrawContext drawCtx_;

    void DetectDarkMode();
    void UpdateThemeColors();
    void UpdateDrawContext();
    void CreateBgGradientBrush();       // 创建窗口渐变背景画刷
    void ApplyDwmBorder(bool active);   // DWM 边框颜色跟随深浅色与激活状态
    void StartAnimationTimer();         // 启动动画帧定时器
    void StopAnimationTimer();          // 停止动画帧定时器

    static constexpr const wchar_t* kWindowClass = L"MoeKoeTaskbarLyricsD2DSettingsClass";
    static constexpr UINT kAnimTimerId = 1;    // 动画帧定时器 ID
    static bool classRegistered_;

    // 延迟关闭消息
    static constexpr UINT kMsgClose = WM_APP + 2;

    // V2 页面数据
    std::unique_ptr<ui::NavView> navView_;
    std::vector<std::unique_ptr<ui::SettingsPage>> pages_;
    int currentPage_{0};
    int panelOffsetX_{0};   // 导航栏左缘偏移（固定贴窗口左缘，恒为 0）
    int contentOffsetX_{0}; // 内容列左缘（导航栏右侧剩余空间内居中）
    ui::UIElement* capturedElement_{nullptr};
    ui::UIElement* hoveredElement_{nullptr};
    ui::ColorRow* activeColorRow_{nullptr};  // 颜色选择器激活时的目标控件

    // 导航栏底部帮助入口与版本号（自绘 RECT，不进控件树；DIP 坐标随 ArrangeUI 更新）
    RECT footerRects_[2]{};
    int  hoverFooterIndex_{-1};
    int  pressedFooterIndex_{-1};
    int  HitFooter(int x, int y) const;  // 命中返回索引（0=问题反馈 1=关于与更新），否则 -1
};

} // namespace moekoe
