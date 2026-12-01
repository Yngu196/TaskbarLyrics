// SPDX-License-Identifier: Apache-2.0
// window_attachment.cpp - 任务栏子窗口附着/脱离实现
#include "taskbar/window_attachment.h"

#include "util/logger.h"

namespace moekoe {

bool WindowAttachment::Attach(HWND window, HWND taskbar) {
    embedded_ = false;
    if (!window || !taskbar || !::IsWindow(taskbar)) return false;
    if (consecutiveFailures_ >= kMaxAttachAttempts) return false;

    ::SetLastError(ERROR_SUCCESS);
    const LONG_PTR originalStyle = ::GetWindowLongPtrW(window, GWL_STYLE);
    if (originalStyle == 0 && ::GetLastError() != ERROR_SUCCESS) {
        ++consecutiveFailures_;
        return false;
    }

    const LONG_PTR childStyle =
        (originalStyle & ~static_cast<LONG_PTR>(WS_POPUP)) | static_cast<LONG_PTR>(WS_CHILD);
    ::SetLastError(ERROR_SUCCESS);
    if (::SetWindowLongPtrW(window, GWL_STYLE, childStyle) == 0 &&
        ::GetLastError() != ERROR_SUCCESS) {
        ++consecutiveFailures_;
        return false;
    }

    ::SetLastError(ERROR_SUCCESS);
    const HWND previousParent = ::SetParent(window, taskbar);
    const DWORD error = ::GetLastError();
    if ((!previousParent && error != ERROR_SUCCESS) || ::GetParent(window) != taskbar) {
        ::SetParent(window, nullptr);
        ::SetWindowLongPtrW(window, GWL_STYLE, originalStyle);
        ++consecutiveFailures_;
        if (consecutiveFailures_ == 1 || consecutiveFailures_ == kMaxAttachAttempts) {
            LogWarn("[TASKBAR-ATTACH] SetParent failed: error=%lu hwnd=%p taskbar=%p attempts=%u\n",
                    error, window, taskbar, consecutiveFailures_);
        }
        return false;
    }

    ::SetWindowPos(window, nullptr, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    embedded_ = true;
    consecutiveFailures_ = 0;
    return true;
}

bool WindowAttachment::Detach(HWND window) {
    if (!window || !::IsWindow(window)) {
        embedded_ = false;
        return false;
    }
    if (::GetParent(window)) {
        ::SetLastError(ERROR_SUCCESS);
        const HWND previousParent = ::SetParent(window, nullptr);
        const DWORD error = ::GetLastError();
        if (!previousParent && error != ERROR_SUCCESS) {
            LogWarn("[TASKBAR-ATTACH] detach failed: error=%lu\n", error);
            return false;
        }
    }
    const LONG_PTR style = ::GetWindowLongPtrW(window, GWL_STYLE);
    const LONG_PTR popupStyle =
        (style & ~static_cast<LONG_PTR>(WS_CHILD)) | static_cast<LONG_PTR>(WS_POPUP);
    ::SetWindowLongPtrW(window, GWL_STYLE, popupStyle);
    ::SetWindowPos(window, nullptr, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    embedded_ = false;
    consecutiveFailures_ = 0;
    return true;
}

} // namespace moekoe
