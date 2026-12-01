// SPDX-License-Identifier: Apache-2.0
// taskbar_window.h - 任务栏嵌入窗口管理（门面类）
//
// 职责: 组合以下子模块，保持外部接口不变
//   - shell_companion:    任务栏几何/全屏检测/WinEvent 钩子/定位计算
//   - taskbar_embedder:   窗口创建/销毁/显隐/SetWindowPos / 拖动/悬停状态
//
// A1 拆分重构 → v0.5.x Shell Companion 独立化
//
#pragma once

#include "taskbar/fullscreen_detector.h"
#include "taskbar/shell_companion.h"
#include "taskbar/taskbar_embedder.h"
#include "taskbar/taskbar_geometry.h"
#include "taskbar/taskbar_selector.h"
#include "taskbar/window_attachment.h"
#include "lyrics/lyrics_data.h"

#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>

namespace moekoe {

// 类型别名：TaskbarPosition / TaskbarInfo 由 taskbar_geometry.h 统一定义
using TaskbarPosition = moekoe::TaskbarPosition;
using TaskbarInfo     = moekoe::TaskbarInfo;

class TaskbarWindow {
public:
    TaskbarWindow();
    ~TaskbarWindow();

    TaskbarWindow(const TaskbarWindow&) = delete;
    TaskbarWindow& operator=(const TaskbarWindow&) = delete;

    // ── 子模块访问（供需要深入控制的外部代码使用）──
    FullscreenDetector& Fullscreen() { return companion_.Fullscreen(); }

    // 创建嵌入任务栏内部的歌词窗口
    //   hInstance : 当前进程实例
    //   hParent   : 可选,任务栏句柄;若为 nullptr,内部自动查找
    // 返回 true 表示成功
    bool Create(HINSTANCE hInstance, HWND hParent = nullptr);

    void Destroy();

    // 句柄访问（委托 embedder_）
    HWND GetHandle() const { return hwnd_; }

    // "attach"=吸附（原有顶层分层窗口）；"embed"=嵌入（任务栏子窗口）
    void SetTaskbarMode(const std::string& mode);
    const std::string& GetTaskbarMode() const { return taskbarMode_; }
    bool IsEmbeddedMode() const { return taskbarMode_ == "embed"; }
    bool IsEmbedded() const { return attachment_.IsEmbedded(); }

    // 主循环每帧调用,检查任务栏尺寸变化并自适应
    void CheckResize() {
        UpdateTaskbarSelection();   // 多任务栏选择：按活动窗口/鼠标所在显示器切换绑定
        companion_.CheckResize(hwnd_);
    }

    // 强制重新计算位置(WM_DPICHANGED / WM_SETTINGCHANGE 时)
    void Reposition();

    // 任务栏信息
    TaskbarInfo GetTaskbarInfo() const { return companion_.GetTaskbarInfo(); }

    // ShellCompanion 访问（用于兼容模式设置等）
    ShellCompanion& GetCompanion() { return companion_; }

    // 静态:查找任务栏窗口（委托 ShellCompanion）
    static HWND FindTaskbarHandle();

    // 悬停状态
    bool IsHovering() const { return isHovering_; }
    bool IsDragging() const { return isDragging_; }

    // 位置锁定：禁止拖动调整位置
    void SetPositionLocked(bool locked) { positionLocked_ = locked; }

    // 完全锁定：禁止拖动+禁止悬停按钮交互
    void SetFullyLocked(bool locked) { fullyLocked_ = locked; }

    // APPBAR 自动隐藏状态查询（供主循环判断是否应跳过渲染）
    bool IsAutoHideHidden() const { return companion_.IsAutoHideHidden(); }

    // 始终置顶（供主循环同步配置到定位层）
    void SetAlwaysShowLyrics(bool v) { companion_.SetAlwaysShowLyrics(v); }
    bool AlwaysShowLyrics() const { return companion_.IsAlwaysShowLyrics(); }

    // 全屏检测隐藏状态查询（供主循环判断是否应跳过渲染）
    bool IsFullscreenHidden() const { return companion_.IsFullscreenHidden(); }
    void SetFullscreenHidden(bool hidden) { companion_.SetFullscreenHidden(hidden, hwnd_); }
    void InvalidatePositionCache() { lastPosRect_ = {-1, -1, -1, -1}; }

    // 拖动偏移（用户手动拖动调整的位置）
    int GetDragOffsetX() const { return dragOffsetX_; }
    int GetDragOffsetY() const { return dragOffsetY_; }
    void SetDragOffset(int x, int y) { dragOffsetX_ = x; dragOffsetY_ = y; }

    // 卡片模式动态宽度（由渲染器测量并写入，0 表示使用默认固定宽度）
    void SetDynamicCardWidthDip(int widthDip) { dynamicCardWidthDip_ = widthDip; }
    int GetDynamicCardWidthDip() const { return dynamicCardWidthDip_; }

    // 卡片最大扩展比例: 0=默认(1/3), 1=50%, 2=100%
    void SetCardMaxExpandRatio(int ratio) { cardMaxExpandRatio_ = ratio; }
    int GetCardMaxExpandRatio() const { return cardMaxExpandRatio_; }

    // 手动窗口宽度覆盖（dp, 0=自动计算；>0 时作为最小宽度，
    // 用于任务栏空闲区域检测异常导致窗口过窄的场景）
    void SetWidthOverride(int widthDip) { widthOverrideDip_ = widthDip; }

    // 显示模式（影响窗口尺寸计算）
    std::string GetDisplayMode() const { return displayMode_; }
    void SetDisplayMode(const std::string& mode) { displayMode_ = mode; }

    // 任务栏显示位置模式（多任务栏选择器）：
    //   mode: "auto"=自动跟随(按活动窗口/鼠标所在显示器切换,默认) | "manual"=手动指定(锁定到所选显示器任务栏)
    //   manualIndex: 手动模式下的目标显示器序号（0-based），auto 模式下忽略
    // 设置后立即触发一次目标任务栏重评估并即时切换
    void SetDisplaySelectionMode(const std::string& mode, int manualIndex);

    // 是否处于垂直任务栏模式（LEFT / RIGHT）
    bool IsVerticalTaskbar() const { return companion_.IsVerticalTaskbar(); }

    // 按钮点击回调
    using ButtonCallback = std::function<void(HoverButton)>;
    void OnButtonClicked(ButtonCallback cb) { onButtonClicked_ = std::move(cb); }

    // 左键单击歌词窗口回调（区别于拖动：按下后位移 ≤4px 视为单击）
    using ClickCallback = std::function<void()>;
    void OnLyricsClicked(ClickCallback cb) { onLyricsClicked_ = std::move(cb); }

    // 右键菜单回调（菜单项命令 ID）
    using ContextMenuCallback = std::function<void(UINT menuId)>;
    void OnContextMenuCommand(ContextMenuCallback cb) { onContextMenuCmd_ = std::move(cb); }

    // 设置消息窗口句柄（用于右键菜单所有者，避免与 Shell_TrayWnd 产生死锁）
    void SetMessageWindow(HWND hMsgWnd) { hMsgWnd_ = hMsgWnd; }

    // 悬停状态变化回调（用于立即触发重绘）
    using HoverChangedCallback = std::function<void()>;
    void OnHoverChanged(HoverChangedCallback cb) { onHoverChanged_ = std::move(cb); }

    // 拖动结束回调（用于持久化拖动偏移）
    using DragEndCallback = std::function<void()>;
    void OnDragEnd(DragEndCallback cb) { onDragEnd_ = std::move(cb); }

    // 窗口类名
    static constexpr const wchar_t* kWindowClass = L"MoeKoeTaskbarLyricsClass";

    // 自定义消息:通知外部(主循环)执行每帧任务
    static constexpr UINT WM_FRAME_TICK = WM_USER + 0x100;
    static constexpr UINT WM_DELAYED_REPOSITION = WM_USER + 0x101;  // WinEvent 触发的延迟定位

private:
    // 窗口过程(静态 + 实例)
    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);

    // 内部定位
    void InternalPosition();
    bool AttachToTaskbar(HWND hTaskbar);
    HoverButton HitTestButton(int x, int y) const;
    void SnapToEmptySpace();
    void ShowLyricsContextMenu();

    // 遮挡守护：检测歌词窗口是否被第三方窗口（如桌面整理工具）盖住，必要时重新置顶
    HWND FindCoverWindow() const;
    bool IsCoveredByOtherWindow() const;
    void EnsureUncovered();
    // 临时诊断：歌词窗口可见性 / 命中窗口变化时输出一次详细现场
    void DiagnosticOcclusion();

    // 多任务栏选择：每帧评估目标（活动窗口/鼠标所在显示器），
    // 经防抖确认后切换绑定任务栏（GWLP_HWNDPARENT + ShellCompanion::Rebind）
    void UpdateTaskbarSelection();

    // 状态
    std::string   taskbarMode_{"attach"};
    WindowAttachment attachment_;
    HINSTANCE     hInstance_{nullptr};
    HWND          hwnd_{nullptr};
    HWND          hMsgWnd_{nullptr};    // 消息窗口句柄，用于右键菜单所有者
    bool          created_{false};
    bool          isHovering_{false};
    bool          trackingMouse_{false};
    bool          isDragging_{false};
    bool          positionLocked_{false};   // 位置锁定：禁止拖动
    bool          fullyLocked_{false};     // 完全锁定：禁止拖动+按钮交互
    RECT          lastPosRect_{-1, -1, -1, -1};  // 上次 SetWindowPos 的坐标，避免无变化时重复提交 DWM
    POINT         dragStartPos_{0, 0};     // 拖动开始时鼠标屏幕坐标
    POINT         dragStartWinPos_{0, 0};  // 拖动开始时窗口屏幕坐标
    POINT         clickDownPos_{0, 0};     // 单击判定：按下时鼠标屏幕坐标
    bool          clickPending_{false};    // 按下后尚未确认是否单击
    int           dragOffsetX_{0};         // 用户拖动产生的累积偏移
    int           dragOffsetY_{0};
    int           dynamicCardWidthDip_{0};  // 卡片模式动态宽度（DIPs），0=使用默认
    int           cardMaxExpandRatio_{0};   // 卡片最大扩展比例: 0=默认(1/3), 1=50%, 2=100%
    int           widthOverrideDip_{0};     // 手动窗口宽度覆盖（DIPs），0=自动
    ULONGLONG     lastCoverRaiseTick_{0};   // 上次因被遮挡而重新置顶的时刻（节流用）
    ULONGLONG     lastCoverLogTick_{0};     // 上次输出遮挡诊断日志的时刻（节流用）
    HWND          lastHitHwnd_{nullptr};    // 诊断：上次歌词中心点命中的窗口
    bool          lastLoggedVisible_{false};// 诊断：上次记录的可见状态
    TaskbarPosition lastPosition_{TaskbarPosition::UNKNOWN};  // 用于检测方位变化（重置拖动偏移）

    std::string   displayMode_{"karaoke"};  // 显示模式: "karaoke" | "card"

    ButtonCallback onButtonClicked_;
    ClickCallback onLyricsClicked_;
    ContextMenuCallback onContextMenuCmd_;
    HoverChangedCallback onHoverChanged_;
    DragEndCallback onDragEnd_;

    // ── v0.5.x: ShellCompanion 封装 Shell 层逻辑 ──
    ShellCompanion companion_;

    // ── 多任务栏选择器（按活动窗口/鼠标所在显示器选择目标任务栏）──
    TaskbarSelector selector_;
};

} // namespace moekoe
