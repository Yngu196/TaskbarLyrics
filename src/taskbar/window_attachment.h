// SPDX-License-Identifier: Apache-2.0
// window_attachment.h - 将歌词窗口真正挂为 Shell_TrayWnd 的子窗口
//
// SetParent 前必须把 WS_POPUP 切换为 WS_CHILD；首次成功也可能返回 nullptr，
// 必须同时检查 GetLastError 与 GetParent。失败时有限次重试。
#pragma once

#include <windows.h>

namespace moekoe {

class WindowAttachment {
public:
    bool Attach(HWND window, HWND taskbar);
    bool Detach(HWND window);
    bool IsEmbedded() const { return embedded_; }

private:
    static constexpr unsigned kMaxAttachAttempts = 12;

    bool embedded_{false};
    unsigned consecutiveFailures_{0};
};

// 子窗口的 SetWindowPos 坐标是父窗口客户区坐标，而定位计算全部基于屏幕坐标。
inline void MapScreenToParent(HWND window, int& x, int& y) {
    HWND parent = ::GetParent(window);
    if (!parent) return;
    POINT pt{x, y};
    ::ScreenToClient(parent, &pt);
    x = pt.x;
    y = pt.y;
}

} // namespace moekoe
