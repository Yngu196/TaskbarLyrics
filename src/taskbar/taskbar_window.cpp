// SPDX-License-Identifier: Apache-2.0
// taskbar_window.cpp - 任务栏歌词窗口实现
// Win11 兼容方案: 独立浮动窗口覆盖在任务栏上方
// (类似 TrafficMonitor / TranslucentTB 的实现方式)
//
// v0.5.x: Shell 层逻辑已迁移至 shell_companion.cpp
#include "taskbar/taskbar_window.h"
#include "core/constants.h"
#include "ui/tray_icon.h"
#include "util/logger.h"

#include <shellapi.h>
#include <windows.h>
#include <windowsx.h>

#include <algorithm>
#include <vector>

namespace moekoe {

// ═════════════════════════════════════════
// 静态：查找任务栏句柄（委托 ShellCompanion）
// ═════════════════════════════════════════

HWND TaskbarWindow::FindTaskbarHandle() {
    return ShellCompanion::FindTaskbarHandle();
}

// ═════════════════════════════════════════
// 构造函数 / 析构函数
// ═════════════════════════════════════════

TaskbarWindow::TaskbarWindow() = default;

TaskbarWindow::~TaskbarWindow() {
    Destroy();
}

// ═════════════════════════════════════════
// 创建 / 销毁
// ═════════════════════════════════════════

bool TaskbarWindow::Create(HINSTANCE hInstance, HWND hParent) {
    if (created_) return true;
    hInstance_ = hInstance;

    // 1) 解析任务栏
    HWND hTaskbar = hParent ? hParent : ShellCompanion::FindTaskbarHandle();
    if (!hTaskbar) return false;

    // 2) 注册窗口类(幂等)
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = 0;
    wc.lpfnWndProc   = &TaskbarWindow::WndProc;
    wc.cbWndExtra    = sizeof(TaskbarWindow*);
    wc.hInstance     = hInstance;
    wc.hCursor       = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr; // 透明背景
    wc.lpszClassName = kWindowClass;
    ::RegisterClassExW(&wc);

    // 3) 创建窗口：吸附模式保留分层顶层窗口；嵌入模式使用无重定向位图的子窗口。
    const DWORD exStyle = IsEmbeddedMode()
        ? (WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP)
        : (WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_LAYERED);
    const DWORD style   = WS_POPUP;

    hwnd_ = ::CreateWindowExW(
        exStyle,
        kWindowClass,
        L"",
        style,
        0, 0, 0, 0,
        nullptr,
        nullptr,
        hInstance,
        this);
    if (!hwnd_) return false;

    companion_.SetEmbeddedMode(IsEmbeddedMode());

    if (IsEmbeddedMode()) {
        // 启动阶段 Explorer 可能尚未就绪，失败时由定时器 7 重试。
        if (!AttachToTaskbar(hTaskbar)) {
            LogWarn("[TASKBAR-WND] initial taskbar attach failed, retrying\n");
            ::SetTimer(hwnd_, 7, 250, nullptr);
        }
    } else {
        // 吸附模式：设为 Shell_TrayWnd 的 owned window
        ::SetWindowLongPtrW(hwnd_, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(hTaskbar));
    }

    // 4) 初始化 ShellCompanion（UIA、WinEvent 钩子）
    companion_.Initialize(hTaskbar, hwnd_);

    // 5) 首次定位：记录 lastPosition_ 防止误判方位变化
    lastPosition_ = companion_.GetTaskbarInfo().position;

    // 6) 延迟首次定位：不在 Create 中调用 InternalPosition，
    //    由外部在 SetDragOffset + SetDisplayMode + SetPositionLocked 全部就绪后
    //    通过 Reposition() 统一触发，避免 dragOffset=(0,0) 的无效定位，
    //    以及 WinEvent 刚安装时 Explorer 瞬态事件导致冻结跳过。
    //    参见 main.cpp WinMain 中 "应用配置中的位置偏移" 之后的 Reposition() 调用。

    created_ = true;

    // 启动 Explorer 重启监测定时器（每 2 秒检查 Shell_TrayWnd 有效性）
    ::SetTimer(hwnd_, 5, 2000, nullptr);

    // 启动遮挡守护定时器（每 500ms 检查是否被第三方窗口覆盖）
    ::SetTimer(hwnd_, 6, 500, nullptr);

    return true;
}

void TaskbarWindow::SetTaskbarMode(const std::string& mode) {
    taskbarMode_ = (mode == "embed") ? "embed" : "attach";
    if (!created_ || !hwnd_ || !::IsWindow(hwnd_)) return;

    const bool embed = IsEmbeddedMode();
    LONG_PTR exStyle = ::GetWindowLongPtrW(hwnd_, GWL_EXSTYLE);
    if (embed) {
        exStyle = (exStyle & ~static_cast<LONG_PTR>(WS_EX_LAYERED)) |
                  static_cast<LONG_PTR>(WS_EX_NOREDIRECTIONBITMAP);
        if (!attachment_.IsEmbedded()) {
            HWND hTaskbar = companion_.GetTaskbarHandle();
            if (!hTaskbar || !::IsWindow(hTaskbar)) hTaskbar = ShellCompanion::FindTaskbarHandle();
            if (!AttachToTaskbar(hTaskbar)) return;
        }
    } else {
        exStyle = (exStyle & ~static_cast<LONG_PTR>(WS_EX_NOREDIRECTIONBITMAP)) |
                  static_cast<LONG_PTR>(WS_EX_LAYERED);
        if (attachment_.IsEmbedded()) attachment_.Detach(hwnd_);
        HWND hTaskbar = companion_.GetTaskbarHandle();
        if (hTaskbar && ::IsWindow(hTaskbar)) {
            ::SetWindowLongPtrW(hwnd_, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(hTaskbar));
        }
    }
    ::SetWindowLongPtrW(hwnd_, GWL_EXSTYLE, exStyle);
    ::SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    companion_.SetEmbeddedMode(embed);
    InvalidatePositionCache();
    Reposition();
}

void TaskbarWindow::Destroy() {
    companion_.Shutdown();
    if (hwnd_ && ::IsWindow(hwnd_)) {
        ::KillTimer(hwnd_, 5);
        ::KillTimer(hwnd_, 6);
        ::KillTimer(hwnd_, 7);
        if (IsEmbeddedMode()) {
            attachment_.Detach(hwnd_);
        } else {
            ::SetWindowLongPtrW(hwnd_, GWLP_HWNDPARENT, 0);
        }
        ::ShowWindow(hwnd_, SW_HIDE);
        ::DestroyWindow(hwnd_);
    }
    hwnd_ = nullptr;
    created_ = false;
}

bool TaskbarWindow::AttachToTaskbar(HWND hTaskbar) {
    if (!hwnd_ || !::IsWindow(hwnd_) || !hTaskbar || !::IsWindow(hTaskbar)) return false;
    if (!attachment_.Attach(hwnd_, hTaskbar)) return false;
    lastPosRect_ = {-1, -1, -1, -1};
    lastPosition_ = companion_.GetTaskbarInfo().position;
    return true;
}

// ═════════════════════════════════════════
// 定位
// ═════════════════════════════════════════

void TaskbarWindow::InternalPosition() {
    if (!hwnd_) return;

    // 检测方位变化 → 重置拖动偏移
    const TaskbarPosition curPos = companion_.GetTaskbarInfo().position;
    const bool changedOrientation =
        (lastPosition_ == TaskbarPosition::LEFT || lastPosition_ == TaskbarPosition::RIGHT) !=
        (curPos == TaskbarPosition::LEFT || curPos == TaskbarPosition::RIGHT);
    if (lastPosition_ != TaskbarPosition::UNKNOWN && changedOrientation) {
        dragOffsetX_ = 0;
        dragOffsetY_ = 0;
        LogDebug("[TASKBAR-WND] 任务栏横纵方向变化，切换位置配置\n");
    }
    lastPosition_ = curPos;

    companion_.PositionLyricsInTaskbar(
        hwnd_, displayMode_, dragOffsetX_, dragOffsetY_, lastPosRect_, dynamicCardWidthDip_,
        cardMaxExpandRatio_, widthOverrideDip_);
}

// ═════════════════════════════════════════
// 遮挡守护：被第三方窗口（如腾讯桌面整理）覆盖后重新置顶
// ═════════════════════════════════════════

// 判断 Z 序上方的某个窗口是否应当忽略（自身 / 任务栏的 owned 窗口 / 桌面与外壳窗口）
static bool ShouldIgnoreCoverWindow(HWND h, HWND hSelf, HWND hTaskbar) {
    if (!h || h == hSelf) return true;
    // 任务栏的其它 owned 窗口（如媒体卡片弹窗）不算遮挡
    if (hTaskbar && ::GetWindow(h, GW_OWNER) == hTaskbar) return true;

    wchar_t cls[64]{};
    if (::GetClassNameW(h, cls, 64) > 0) {
        static const wchar_t* kIgnoreClasses[] = {
            L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd",
            L"MoeKoeTaskbarLyricsClass"
        };
        for (const wchar_t* name : kIgnoreClasses) {
            if (::lstrcmpW(cls, name) == 0) return true;
        }
    }
    return false;
}

HWND TaskbarWindow::FindCoverWindow() const {
    if (!hwnd_ || !::IsWindowVisible(hwnd_)) return nullptr;

    RECT myRect{};
    if (!::GetWindowRect(hwnd_, &myRect)) return nullptr;
    if (myRect.right <= myRect.left || myRect.bottom <= myRect.top) return nullptr;

    HWND hTaskbar = companion_.GetTaskbarHandle();

    // 从歌词窗口往上遍历 Z 序：返回第一个与歌词区域相交的可见窗口
    for (HWND h = ::GetWindow(hwnd_, GW_HWNDPREV); h != nullptr; h = ::GetWindow(h, GW_HWNDPREV)) {
        if (ShouldIgnoreCoverWindow(h, hwnd_, hTaskbar)) continue;
        if (!::IsWindowVisible(h) || ::IsIconic(h)) continue;

        RECT r{};
        if (!::GetWindowRect(h, &r)) continue;
        RECT inter{};
        if (::IntersectRect(&inter, &r, &myRect)) return h;
    }
    return nullptr;
}

bool TaskbarWindow::IsCoveredByOtherWindow() const {
    return FindCoverWindow() != nullptr;
}

void TaskbarWindow::DiagnosticOcclusion() {
    if (!hwnd_) return;

    const bool visible = ::IsWindowVisible(hwnd_) != 0;
    RECT r{};
    ::GetWindowRect(hwnd_, &r);
    const POINT pt{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
    const HWND hit = (r.right > r.left && r.bottom > r.top && r.left > -10000)
                         ? ::WindowFromPoint(pt) : nullptr;

    // 仅在可见性或命中窗口发生变化时输出，避免日志膨胀
    if (visible == lastLoggedVisible_ && hit == lastHitHwnd_) return;
    lastLoggedVisible_ = visible;
    lastHitHwnd_ = hit;

    Log("[OCCLUSION] lyrics visible=%d fullscreenHidden=%d autoHideHidden=%d rect=(%ld,%ld,%ld,%ld)\n",
        (int)visible, (int)companion_.IsFullscreenHidden(), (int)companion_.IsAutoHideHidden(),
        r.left, r.top, r.right, r.bottom);

    if (hit && hit != hwnd_) {
        HWND root = ::GetAncestor(hit, GA_ROOT);
        HWND rootOwner = ::GetAncestor(hit, GA_ROOTOWNER);
        wchar_t cls[128]{};
        wchar_t clsRoot[128]{};
        ::GetClassNameW(hit, cls, 127);
        if (root) ::GetClassNameW(root, clsRoot, 127);

        DWORD pid = 0;
        ::GetWindowThreadProcessId(hit, &pid);
        wchar_t exePath[MAX_PATH]{};
        DWORD exeLen = MAX_PATH;
        HANDLE hProc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hProc) {
            ::QueryFullProcessImageNameW(hProc, 0, exePath, &exeLen);
            ::CloseHandle(hProc);
        }

        RECT hr{};
        ::GetWindowRect(hit, &hr);
        Log("[OCCLUSION] hit=%p class=%ls root=%p(%ls) rootOwner=%p exe=%ls pid=%lu exstyle=0x%lX rect=(%ld,%ld,%ld,%ld)\n",
            hit, cls, root, clsRoot, rootOwner, exePath, pid,
            ::GetWindowLongW(hit, GWL_EXSTYLE),
            hr.left, hr.top, hr.right, hr.bottom);
    }
}

void TaskbarWindow::EnsureUncovered() {
    if (!hwnd_) return;
    DiagnosticOcclusion();

    if (!::IsWindowVisible(hwnd_)) return;
    if (companion_.IsFullscreenHidden()) return;
    if (isDragging_) return;

    HWND cover = FindCoverWindow();
    if (!cover) return;

    // 诊断日志（5 秒最多一条）：记录覆盖窗口的类名/进程/样式，便于定位第三方工具
    const ULONGLONG now = ::GetTickCount64();
    if (now - lastCoverLogTick_ > 5000) {
        lastCoverLogTick_ = now;
        wchar_t cls[128]{};
        ::GetClassNameW(cover, cls, 127);
        DWORD pid = 0;
        ::GetWindowThreadProcessId(cover, &pid);
        wchar_t exePath[MAX_PATH]{};
        DWORD exeLen = MAX_PATH;
        HANDLE hProc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (hProc) {
            ::QueryFullProcessImageNameW(hProc, 0, exePath, &exeLen);
            ::CloseHandle(hProc);
        }
        RECT r{};
        ::GetWindowRect(cover, &r);
        Log("[TASKBAR-WND] 歌词被遮挡: class=%ls exe=%ls pid=%lu exstyle=0x%lX rect=(%ld,%ld,%ld,%ld)\n",
            cls, exePath, pid, ::GetWindowLongW(cover, GWL_EXSTYLE),
            r.left, r.top, r.right, r.bottom);
    }

    // 节流：1.5 秒内最多重排一次，避免与覆盖窗口反复争夺 Z 序
    if (lastCoverRaiseTick_ != 0 && now - lastCoverRaiseTick_ < 1500) return;
    lastCoverRaiseTick_ = now;

    // 嵌入模式只需在任务栏子窗口中置前；吸附模式沿用原有 topmost 提升。
    ::SetWindowPos(hwnd_, IsEmbeddedMode() ? HWND_TOP : HWND_TOPMOST, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

    // 校验提升是否奏效，便于判断对方是否同样强制置顶
    if (HWND still = FindCoverWindow()) {
        wchar_t cls2[128]{};
        ::GetClassNameW(still, cls2, 127);
        Log("[TASKBAR-WND] 置顶后仍被遮挡: class=%ls\n", cls2);
    }
}

void TaskbarWindow::Reposition() {
    InternalPosition();
}

// ═════════════════════════════════════════
// 多任务栏选择（每帧由 CheckResize 触发）
// ═════════════════════════════════════════

void TaskbarWindow::SetDisplaySelectionMode(const std::string& mode, int manualIndex) {
    selector_.SetManualMode(mode == "manual");
    selector_.SetManualIndex(manualIndex);

    // 模式/目标变更：立即触发一次目标任务栏重评估与即时切换，
    // 使"手动指定"锁定与"自动跟随"恢复都能即时生效，无需等待下一帧
    UpdateTaskbarSelection();
    // 若发生切换，UpdateTaskbarSelection 内部已重新定位；
    // 未切换时也确保按当前任务栏刷新一次位置基准
    Reposition();
}

void TaskbarWindow::UpdateTaskbarSelection() {
    if (!hwnd_) return;

    bool shouldSwitch = false;
    HWND cur    = companion_.GetTaskbarHandle();
    HWND target = selector_.SelectTarget(hwnd_, cur, shouldSwitch);
    if (!shouldSwitch || !target || target == cur) return;
    if (!::IsWindow(target)) return;

    Log("[TASKBAR-WND] switch bound taskbar %p -> %p\n", cur, target);

    if (IsEmbeddedMode()) {
        if (!AttachToTaskbar(target)) return;
    } else {
        ::SetWindowLongPtrW(hwnd_, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(target));
    }

    // 复用 Explorer 重启恢复路径：更新句柄 / 重检测方位 / 重装 WinEvent 钩子 / 重置稳定跟踪
    companion_.Rebind(target, hwnd_);

    // 跨任务栏切换：定位基准与拖动偏移不再适用，统一重置
    lastPosRect_ = {-1, -1, -1, -1};
    dragOffsetX_ = 0;
    dragOffsetY_ = 0;
    lastPosition_ = companion_.GetTaskbarInfo().position;

    // 立即按新任务栏重新定位
    InternalPosition();
}

// ═════════════════════════════════════════
// 拖动后吸附
// ═════════════════════════════════════════

void TaskbarWindow::SnapToEmptySpace() {
    if (!hwnd_) return;

    // 委托 ShellCompanion 执行采样检测和 SetWindowPos
    companion_.SnapToEmptySpace(hwnd_);

    // 更新拖动偏移量（SnapToEmptySpace 不修改偏移量，
    // 偏移量更新在 WndProc WM_LBUTTONUP 中完成）
}

void TaskbarWindow::ShowLyricsContextMenu() {
    if (!hwnd_) return;

    HMENU hMenu = ::CreatePopupMenu();
    if (!hMenu) return;

    ::AppendMenuW(hMenu, MF_STRING, ID_MENU_OPEN_MOEKOE, L"打开 MoeKoeMusic");
    ::AppendMenuW(hMenu, MF_STRING, ID_MENU_SETTINGS, L"设置...");

    // 导出日志
    ::AppendMenuW(hMenu, MF_STRING, ID_MENU_EXPORT_LOG, L"导出日志...");

    ::AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    ::AppendMenuW(hMenu, MF_STRING, ID_MENU_RECONNECT, L"重新连接");

    ::AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    // 翻译模式子菜单（根据显示模式显示不同选项）
    HMENU hTransMenu = ::CreatePopupMenu();
    if (displayMode_ == "card") {
        // 卡片模式：三态翻译选项
        ::AppendMenuW(hTransMenu, MF_STRING, ID_MENU_TRANSLATION_MODE,     L"仅原文");
        ::AppendMenuW(hTransMenu, MF_STRING, ID_MENU_TRANSLATION_MODE + 1, L"仅翻译");
        ::AppendMenuW(hTransMenu, MF_STRING, ID_MENU_TRANSLATION_MODE + 2, L"原文+翻译");
    } else {
        // 卡拉OK模式：仅"原/译"切换
        ::AppendMenuW(hTransMenu, MF_STRING, ID_MENU_TRANSLATION_MODE,     L"原（显示原文）");
        ::AppendMenuW(hTransMenu, MF_STRING, ID_MENU_TRANSLATION_MODE + 1, L"译（显示译文）");
    }
    ::AppendMenuW(hMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(hTransMenu), L"翻译模式");

    ::AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    UINT lockPosFlags = MF_STRING | (positionLocked_ ? MF_CHECKED : MF_UNCHECKED);
    ::AppendMenuW(hMenu, lockPosFlags, ID_MENU_LOCK_POS, L"锁定位置");

    UINT lockFullFlags = MF_STRING | (fullyLocked_ ? MF_CHECKED : MF_UNCHECKED);
    ::AppendMenuW(hMenu, lockFullFlags, ID_MENU_LOCK_FULL, L"完全锁定");

    // 始终置顶（状态每帧由主循环同步到 companion_）
    UINT alwaysTopFlags = MF_STRING | (companion_.IsAlwaysShowLyrics() ? MF_CHECKED : MF_UNCHECKED);
    ::AppendMenuW(hMenu, alwaysTopFlags, ID_MENU_ALWAYS_TOP, L"始终置顶");

    ::AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    ::AppendMenuW(hMenu, MF_STRING, ID_MENU_EXIT, L"退出");

    // 计算菜单位置：水平居中对齐到歌词窗口，垂直方向紧贴任务栏外侧
    // - 水平：以歌词窗口中心为锚点，用 TPM_CENTERALIGN 让菜单水平居中
    // - 垂直：菜单边缘紧贴任务栏外边缘（底任务栏→菜单底贴任务栏顶；顶任务栏→菜单顶贴任务栏底）
    POINT pt{};
    const RECT tbRect = companion_.GetTaskbarRect();
    const TaskbarPosition tbPos = companion_.GetTaskbarInfo().position;

    // 取歌词窗口矩形作为水平锚点（fallback 到任务栏矩形）
    RECT rcLyrics{};
    if (!::GetWindowRect(hwnd_, &rcLyrics)) {
        rcLyrics = tbRect;
    }

    switch (tbPos) {
    case TaskbarPosition::BOTTOM:
        pt.x = (rcLyrics.left + rcLyrics.right) / 2;  // 歌词窗口水平中心
        pt.y = tbRect.top; // 菜单底部紧贴任务栏顶部
        break;
    case TaskbarPosition::TOP:
        pt.x = (rcLyrics.left + rcLyrics.right) / 2;
        pt.y = tbRect.bottom; // 菜单顶部紧贴任务栏底部
        break;
    case TaskbarPosition::LEFT:
        pt.x = tbRect.right; // 菜单左边紧贴任务栏右边
        pt.y = (rcLyrics.top + rcLyrics.bottom) / 2;  // 歌词窗口垂直中心
        break;
    case TaskbarPosition::RIGHT:
        pt.x = tbRect.left; // 菜单右边紧贴任务栏左边
        pt.y = (rcLyrics.top + rcLyrics.bottom) / 2;
        break;
    default:
        ::GetCursorPos(&pt);
        break;
    }

    // 使用消息窗口（而非歌词窗口）作为菜单所有者
    // 原因：歌词窗口通过 GWLP_HWNDPARENT 绑定到 Shell_TrayWnd，
    // 若用歌词窗口做 TrackPopupMenuEx 的所有者，其内部模态消息循环
    // 可能与任务栏的消息处理产生死锁，导致程序卡死
    HWND hMenuOwner = hMsgWnd_ ? hMsgWnd_ : hwnd_;
    ::SetForegroundWindow(hMenuOwner);

    UINT trackFlags = TPM_RIGHTBUTTON | TPM_RETURNCMD;
    // 根据任务栏方向选择菜单展开方向
    switch (tbPos) {
    case TaskbarPosition::BOTTOM:
        trackFlags |= TPM_CENTERALIGN | TPM_BOTTOMALIGN | TPM_VERNEGANIMATION;
        break;
    case TaskbarPosition::TOP:
        trackFlags |= TPM_CENTERALIGN | TPM_TOPALIGN | TPM_VERNEGANIMATION;
        break;
    case TaskbarPosition::LEFT:
        trackFlags |= TPM_CENTERALIGN | TPM_LEFTALIGN | TPM_HORNEGANIMATION;
        break;
    case TaskbarPosition::RIGHT:
        trackFlags |= TPM_CENTERALIGN | TPM_RIGHTALIGN | TPM_HORNEGANIMATION;
        break;
    default:
        trackFlags |= TPM_VERNEGANIMATION;
        break;
    }

    const auto cmd = ::TrackPopupMenuEx(
        hMenu, trackFlags, pt.x, pt.y, hMenuOwner, nullptr);

    ::DestroyMenu(hMenu);

    if (cmd != 0 && onContextMenuCmd_) {
        onContextMenuCmd_(static_cast<UINT>(cmd));
    }
}

// ═════════════════════════════════════════
// 按钮命中测试
// ═════════════════════════════════════════

HoverButton TaskbarWindow::HitTestButton(int x, int y) const {
    if (!hwnd_) return HoverButton::None;

    RECT rc{};
    ::GetWindowRect(hwnd_, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;

    const bool isVert = IsVerticalTaskbar();

    if (isVert) {
        // 垂直任务栏：按钮垂直堆叠
        const int btnSize = std::min(static_cast<int>(w * 0.7), 28);
        const int spacing = 2;
        const int totalBtnHeight = btnSize * 3 + spacing * 2;
        const int btnX = (w - btnSize) / 2;
        const int startY = (h - totalBtnHeight) / 2;

        if (x < btnX || x > btnX + btnSize) return HoverButton::None;

        int nextY = startY + (btnSize + spacing) * 2;
        if (y >= nextY && y <= nextY + btnSize) return HoverButton::Next;

        int ppY = startY + btnSize + spacing;
        if (y >= ppY && y <= ppY + btnSize) return HoverButton::PlayPause;

        if (y >= startY && y <= startY + btnSize) return HoverButton::Prev;

        return HoverButton::None;
    }

    // 水平任务栏：按钮水平排列
    const int btnSize = static_cast<int>(h * 0.7);
    const int btnY = (h - btnSize) / 2;
    const int spacing = 2;
    const int totalBtnWidth = btnSize * 3 + spacing * 2;
    const int startX = (w - totalBtnWidth) / 2;

    if (y < btnY || y > btnY + btnSize) return HoverButton::None;

    int nextX = startX + (btnSize + spacing) * 2;
    if (x >= nextX && x <= nextX + btnSize) return HoverButton::Next;

    int ppX = startX + btnSize + spacing;
    if (x >= ppX && x <= ppX + btnSize) return HoverButton::PlayPause;

    if (x >= startX && x <= startX + btnSize) return HoverButton::Prev;

    return HoverButton::None;
}

// ═════════════════════════════════════════
// 窗口过程
// ═════════════════════════════════════════

LRESULT CALLBACK TaskbarWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    TaskbarWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<TaskbarWindow*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<TaskbarWindow*>(
            ::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (!self) return ::DefWindowProcW(hwnd, msg, wParam, lParam);

    switch (msg) {
    case WM_NCHITTEST:
        // 子窗口透明区域也需要接收鼠标消息；吸附模式沿用默认命中测试。
        return self->IsEmbeddedMode() ? HTCLIENT : ::DefWindowProcW(hwnd, msg, wParam, lParam);
    case WM_MOUSEMOVE: {
        if (self->fullyLocked_) return 0;

        bool changed = false;
        if (!self->isHovering_) {
            self->isHovering_ = true;
            changed = true;
        }

        if (self->isDragging_) {
            POINT cur{};
            ::GetCursorPos(&cur);
            int dx = cur.x - self->dragStartPos_.x;
            int dy = cur.y - self->dragStartPos_.y;

            // 单击判定：按下后位移不超过 4px 视为单击，不移动窗口
            if (self->clickPending_) {
                const int adx = dx < 0 ? -dx : dx;
                const int ady = dy < 0 ? -dy : dy;
                if (adx > 4 || ady > 4) {
                    self->clickPending_ = false;
                }
            }

            if (!self->clickPending_) {
            RECT wr{};
            ::GetWindowRect(hwnd, &wr);

            int newWx = wr.left;
            int newWy = wr.top;

            switch (self->companion_.GetTaskbarInfo().position) {
            case TaskbarPosition::BOTTOM:
            case TaskbarPosition::TOP:
                newWx = self->dragStartWinPos_.x + dx;
                break;
            case TaskbarPosition::LEFT:
            case TaskbarPosition::RIGHT:
                newWy = self->dragStartWinPos_.y + dy;
                break;
            }

            RECT tbRect = self->companion_.GetTaskbarRect();
            const int winW = wr.right - wr.left;
            const int winH = wr.bottom - wr.top;

            if (newWx < tbRect.left) newWx = tbRect.left;
            if (newWx + winW > tbRect.right) newWx = tbRect.right - winW;
            if (newWy < tbRect.top) newWy = tbRect.top;
            if (newWy + winH > tbRect.bottom) newWy = tbRect.bottom - winH;

            int autoX = self->dragStartWinPos_.x - self->dragOffsetX_;
            int autoY = self->dragStartWinPos_.y - self->dragOffsetY_;
            self->dragOffsetX_ = newWx - autoX;
            self->dragOffsetY_ = newWy - autoY;

            self->dragStartPos_ = cur;
            self->dragStartWinPos_.x = newWx;
            self->dragStartWinPos_.y = newWy;

            if (self->IsEmbeddedMode()) MapScreenToParent(hwnd, newWx, newWy);
            ::SetWindowPos(hwnd, nullptr, newWx, newWy, 0, 0,
                           SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
        if (!self->trackingMouse_) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            tme.dwHoverTime = HOVER_DEFAULT;
            ::TrackMouseEvent(&tme);
            self->trackingMouse_ = true;
        }
        if (changed && self->onHoverChanged_) {
            self->onHoverChanged_();
        }
        return 0;
    }
    case WM_MOUSELEAVE: {
        self->isHovering_ = false;
        self->trackingMouse_ = false;
        if (self->onHoverChanged_) {
            self->onHoverChanged_();
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        int x = GET_X_LPARAM(lParam);
        int y = GET_Y_LPARAM(lParam);

        if (self->fullyLocked_) return 0;

        HoverButton btn = self->HitTestButton(x, y);
        if (btn != HoverButton::None && self->onButtonClicked_) {
            self->onButtonClicked_(btn);
            return 0;
        }

        // 单击判定：位置锁定时也允许单击（用于弹出/关闭歌曲卡片）
        if (self->onLyricsClicked_) {
            self->clickPending_ = true;
            ::GetCursorPos(&self->clickDownPos_);
            ::SetCapture(hwnd);
        }

        if (!self->positionLocked_) {
            self->isDragging_ = true;
            ::GetCursorPos(&self->dragStartPos_);
            RECT wr{};
            ::GetWindowRect(hwnd, &wr);
            self->dragStartWinPos_.x = wr.left;
            self->dragStartWinPos_.y = wr.top;
            if (::GetCapture() != hwnd) ::SetCapture(hwnd);
            if (self->onHoverChanged_) self->onHoverChanged_();
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        if (self->clickPending_) {
            // 位移未超过阈值的按下-抬起：单击
            self->clickPending_ = false;
            self->isDragging_ = false;
            ::ReleaseCapture();
            if (self->onHoverChanged_) {
                self->onHoverChanged_();
            }
            if (self->onLyricsClicked_) {
                self->onLyricsClicked_();
            }
            return 0;
        }
        if (self->isDragging_) {
            self->isDragging_ = false;
            ::ReleaseCapture();
            self->SnapToEmptySpace();
            if (self->onHoverChanged_) {
                self->onHoverChanged_();
            }
            if (self->onDragEnd_) {
                self->onDragEnd_();
            }
        }
        return 0;
    }
    case WM_RBUTTONUP: {
        self->ShowLyricsContextMenu();
        return 0;
    }
    case WM_DPICHANGED: {
        self->dragOffsetX_ = 0;
        self->dragOffsetY_ = 0;
        self->InternalPosition();
        return 0;
    }
    case WM_SETTINGCHANGE: {
        if (wParam == SPI_SETWORKAREA || wParam == SPI_SETNONCLIENTMETRICS) {
            ::DefWindowProcW(hwnd, msg, wParam, lParam);
            if (self && hwnd) {
                self->companion_.RequestReposition(hwnd);
            }
        }
        return 0;
    }
    case WM_DISPLAYCHANGE: {
        // 显示器布局变化：强制任务栏选择器重新枚举全部任务栏
        self->selector_.Reset();
        // 仅当任务栏方位真正变化时才重置偏移，避免睡眠唤醒误清零
        const TaskbarPosition prevPos = self->companion_.GetTaskbarInfo().position;
        self->companion_.Geometry().Detect(self->companion_.GetTaskbarHandle());
        const TaskbarPosition newPos = self->companion_.GetTaskbarInfo().position;

        if (prevPos != newPos && prevPos != TaskbarPosition::UNKNOWN) {
            self->dragOffsetX_ = 0;
            self->dragOffsetY_ = 0;
            LogDebug("[TASKBAR-WND] WM_DISPLAYCHANGE: orientation changed, resetting offsets\n");
        } else {
            LogDebug("[TASKBAR-WND] WM_DISPLAYCHANGE: same orientation, preserving offsets\n");
        }
        self->InternalPosition();
        return 0;
    }
    case WM_POWERBROADCAST: {
        if (wParam == PBT_APMRESUMEAUTOMATIC) {
            LogDebug("[TASKBAR-WND] PBT_APMRESUMEAUTOMATIC: refreshing taskbar\n");
            // 休眠唤醒：任务栏集合可能变化，强制选择器重新枚举
            self->selector_.Reset();
            HWND hNewTaskbar = ShellCompanion::FindTaskbarHandle();
            if (hNewTaskbar && hNewTaskbar != self->companion_.GetTaskbarHandle()) {
                const bool rebound = self->IsEmbeddedMode()
                    ? self->AttachToTaskbar(hNewTaskbar) : true;
                if (rebound && !self->IsEmbeddedMode()) {
                    ::SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(hNewTaskbar));
                }
                if (rebound) self->companion_.RefreshTaskbarHandle(hNewTaskbar);
            }
            self->InvalidatePositionCache();
            self->InternalPosition();
        }
        return 0;
    }
    case WM_DESTROY: {
        // 主消息循环已在 Cleanup 阶段退出，PostQuitMessage 不再需要
        return 0;
    }
    case WM_TIMER:
        if (wParam == 2 && self) {
            // SetWinEventHook → 16ms 延迟 → 此时 DWM 已稳定 → 正确定位
            ::KillTimer(hwnd, 2);
            self->InternalPosition();
        } else if (wParam == 3) {
            // Start Menu 关闭 300ms 后解锁，Explorer Rect 已恢复
            ::KillTimer(hwnd, 3);
            self->companion_.UnlockShellInteraction(3);
            if (self) self->InternalPosition();
        } else if (wParam == 4) {
            // Win11 Start Menu 关闭 300ms 后解锁（ForegroundHook 触发）
            ::KillTimer(hwnd, 4);
            self->companion_.UnlockShellInteraction(4);
            if (self) self->InternalPosition();
        } else if (wParam == 5 && self) {
            // Explorer 重启监测：检查 Shell_TrayWnd 句柄有效性
            HWND hCurTaskbar = self->companion_.GetTaskbarHandle();
            if (hCurTaskbar && ::IsWindow(hCurTaskbar)) {
                return 0;  // 句柄有效，无需处理
            }

            LogWarn("[TASKBAR-WND] Explorer restart detected: Shell_TrayWnd handle %p invalid\n", hCurTaskbar);

            // 恢复流程：循环尝试查找新的 Shell_TrayWnd，最多 10 秒
            HWND hNewTaskbar = nullptr;
            constexpr int kMaxRetries = 20;
            constexpr int kRetryIntervalMs = 500;
            for (int i = 0; i < kMaxRetries; ++i) {
                ::Sleep(kRetryIntervalMs);
                hNewTaskbar = ShellCompanion::FindTaskbarHandle();
                if (hNewTaskbar && ::IsWindow(hNewTaskbar)) {
                    break;
                }
                hNewTaskbar = nullptr;
            }

            if (hNewTaskbar) {
                Log("[TASKBAR-WND] Explorer restart recovery: found new Shell_TrayWnd %p\n", hNewTaskbar);
                // Explorer 重启后任务栏集合重建，强制选择器重新枚举
                self->selector_.Reset();
                // 重新绑定
                bool rebound = true;
                if (self->IsEmbeddedMode()) {
                    rebound = self->AttachToTaskbar(hNewTaskbar);
                } else {
                    ::SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(hNewTaskbar));
                }
                if (!rebound) return 0;
                self->companion_.Rebind(hNewTaskbar, hwnd);
                // 重置位置缓存和方位，重新定位
                self->lastPosRect_ = {-1, -1, -1, -1};
                self->lastPosition_ = self->companion_.GetTaskbarInfo().position;
                self->InternalPosition();
                Log("[TASKBAR-WND] Explorer restart recovery: rebind complete\n");
            } else {
                LogWarn("[TASKBAR-WND] Explorer restart recovery: failed to find new Shell_TrayWnd after %dms\n",
                         kMaxRetries * kRetryIntervalMs);
            }
        } else if (wParam == 6 && self) {
            // 遮挡守护：桌面整理等第三方窗口交互后可能把歌词窗口盖住
            self->EnsureUncovered();
        } else if (wParam == 7 && self) {
            // 嵌入模式的延迟附着重试
            HWND hTarget = self->companion_.GetTaskbarHandle();
            if (!hTarget || !::IsWindow(hTarget)) hTarget = ShellCompanion::FindTaskbarHandle();
            if (hTarget && self->AttachToTaskbar(hTarget)) {
                ::KillTimer(hwnd, 7);
                self->companion_.Rebind(hTarget, hwnd);
                self->InvalidatePositionCache();
                self->InternalPosition();
            }
        }
        return 0;
    case TaskbarWindow::WM_DELAYED_REPOSITION:
        if (self) {
            ::KillTimer(hwnd, 2);
            // 兼容模式 SlowReposition：延长延迟从 16ms 到 100ms
            const int delayMs = self->companion_.HasCompatFlag(CompatSlowReposition) ? 100 : 16;
            ::SetTimer(hwnd, 2, delayMs, nullptr);
        }
        return 0;
    default:
        break;
    }
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace moekoe
