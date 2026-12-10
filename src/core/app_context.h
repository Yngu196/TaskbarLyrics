// SPDX-License-Identifier: Apache-2.0
// app_context.h - 全局应用上下文与应用辅助函数
//
// 从 main.cpp 提取，承载跨模块共享的应用状态与帧渲染逻辑。
//
#pragma once

#include "config/config.h"
#include "ui/d2d_settings_window.h"
#include "net/http_server.h"
#include "lyrics/lyrics_parser.h"
#include "net/native_messaging.h"
#include "render/renderer.h"
#include "render/spectrum_capture.h"
#include "taskbar/taskbar_window.h"
#include "taskbar/media_card_window.h"
#include "ui/tray_icon.h"
#include "net/websocket_client.h"

#include <windows.h>
#include <atomic>
#include <memory>
#include <string>

namespace moekoe {

// 全局应用上下文（成员按声明顺序构造，按逆序析构）
// 析构顺序设计：被依赖的对象最后析构。
//   config 最先声明 → 最后析构（renderer/tray 等模块可能在其析构期间访问 config）
//   taskbarWindow 须在 renderer 之后声明 → 先于 renderer 析构（释放对 renderer 的引用）
struct AppContext {
    HINSTANCE                hInstance{nullptr};
    HWND                     hwnd{nullptr};
    // HTTP / Native Host 工作线程也会请求退出；使用原子标志避免主消息循环
    // 与后台回调并发读写时丢失退出请求。
    std::atomic<bool>        running{true};

    // 动态卡片宽度缩回滞回计时器
    ULONGLONG                shrinkStartTick_{0};

    // 主循环复用的帧状态缓冲（每帧 FillCurrentRenderState 写入，
    // 复用字符串/频谱容量，避免 60Hz 下反复堆分配）
    RenderState              frameState_;

    // 托盘歌词提示去重：仅当前歌词行变化时才转换并 SetTooltip
    std::string              lastTooltipLine_;

    // 空闲内存回收状态（见 UpdateIdleMemoryTrim）
    ULONGLONG                idleSinceTick_{0};   // 首次观测到非播放的时刻
    ULONGLONG                lastTrimTick_{0};    // 上次修剪工作集的时刻
    ULONGLONG                firstFrameTick_{0};  // 首帧时间戳（启动 30s 后做一次性修剪）
    bool                     startupTrimDone_{false};

    // debug 模式性能监控计数器（仅当 config.debugLog 时启用）
    // 每隔 PERF_STATS_INTERVAL_MS 毫秒汇总一次并写入 debug.log
    ULONGLONG                perfLastTick_{0};      // 上次统计的时间戳（GetTickCount64）
    UINT                     perfFrameCount_{0};    // 区间内 WM_TIMER 触发次数
    std::atomic<UINT>        perfWsMsgCount_{0};    // 区间内 OnLyrics 回调次数（跨线程累加）

    // RAII 管理的组件（按声明顺序构造，按逆序析构）
    std::unique_ptr<Config>               config;          // 最先声明，最后析构
    std::unique_ptr<NativeMessagingHost>  nativeHost;
    std::unique_ptr<D2DSettingsWindow>    d2dSettingsWindow;
    std::unique_ptr<HttpServer>           httpServer;
    std::unique_ptr<WebSocketClient>      wsClient;
    std::unique_ptr<LyricsParser>         parser;
    std::unique_ptr<SpectrumCapture>     spectrumCapture;
    std::unique_ptr<TaskbarRenderer>      renderer;        // 依赖 taskbarWindow 的 HWND
    std::unique_ptr<TaskbarWindow>        taskbarWindow;   // 先于 renderer 析构
    std::unique_ptr<MediaCardWindow>      mediaCard;       // 歌曲卡片弹窗（先于 taskbarWindow 析构）
    std::unique_ptr<TrayIcon>            tray;            // 最后声明，最先析构
};

// 工具: 把 UTF-8 字符串限制到 Windows Tooltip 长度
std::wstring ToTooltipWide(const std::string& s);

// 应用渲染器配置（直接传递 AppearanceConfig，无需逐字段拷贝）
void ApplyRendererSettings(AppContext& app);

// 帧定时器处理：从 parser 取渲染状态并驱动 renderer
// 从 MsgWndProc 的 WM_TIMER / WM_FRAME_TICK 分支提取
void HandleFrameTick(AppContext& app);

// 悬停/拖动重绘请求处理（WM_RENDER_UPDATE）
void HandleRenderUpdate(AppContext& app);

// 空闲内存回收：长时间未播放且无弹出窗口时修剪进程工作集（堆压缩 + WorkingSet 释放）。
// playing：当前是否正在播放；popupVisible：媒体卡片/设置窗口等高频绘制窗口是否可见。
void UpdateIdleMemoryTrim(AppContext& app, bool playing, bool popupVisible);

// 释放可归还给操作系统的内存：压缩 CRT 堆 + 清空进程工作集。
// 用于设置窗口关闭后与长时间空闲时，让任务管理器中的内存占用回落。
void TrimProcessMemory();

} // namespace moekoe
