// SPDX-License-Identifier: Apache-2.0
// app_context.cpp - 应用上下文辅助函数实现
//
// 从 main.cpp 提取：
//   - ToTooltipWide / ApplyRendererSettings（通用辅助）
//   - HandleFrameTick（帧渲染流程，原 MsgWndProc WM_TIMER 分支）
//   - HandleRenderUpdate（悬停重绘，原 MsgWndProc WM_RENDER_UPDATE 分支）
//
#include "core/app_context.h"

#include "core/constants.h"
#include "util/logger.h"
#include "util/string_utils.h"

#include <psapi.h>
#include <malloc.h>

#pragma comment(lib, "psapi.lib")

#include <algorithm>
#include <cmath>

namespace moekoe {

using namespace moekoe::constants;

// 日志快捷方式（使用统一日志系统）
using moekoe::Log;
using moekoe::LogError;

// 工具: 把 UTF-8 字符串限制到 Windows Tooltip 长度
std::wstring ToTooltipWide(const std::string& s) {
    return Utf8ToWideTruncated(s, WINDOWS_TOOLTIP_MAX_LEN);
}

// PROCESS_MEMORY_COUNTERS_EX2 的本地定义（SDK 头文件按 NTDDI_WIN10_CU 门槛隐藏），
// 提供 PrivateWorkingSetSize（即任务管理器"专用工作集"）与共享提交用量
struct ProcessMemoryCountersEx2 : PROCESS_MEMORY_COUNTERS_EX {
    SIZE_T  PrivateWorkingSetSize;
    ULONG64 SharedCommitUsage;
};

// ═════ 内存回收辅助 ═════
// 压缩 CRT 堆并清空进程工作集：把可回收的物理页归还给操作系统，
// 使任务管理器中的内存占用回落。代价是下次访问这些页时有少量软缺页，
// 因此只在"确定空闲"的时刻调用（设置窗口关闭后、长时间未播放时）。
void TrimProcessMemory() {
    ::_heapmin();  // 释放堆中空闲的段
    ::SetProcessWorkingSetSize(::GetCurrentProcess(),
                               static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

namespace {

// 空闲判定阈值：连续 10 分钟未播放才开始修剪
constexpr ULONGLONG kIdleTrimDelayMs = 10 * 60 * 1000;
// 空闲期间重复修剪的最小间隔（防止缓存增长后内存缓慢回升）
constexpr ULONGLONG kIdleTrimIntervalMs = 60 * 60 * 1000;

} // namespace

void UpdateIdleMemoryTrim(AppContext& app, bool playing, bool popupVisible) {
    const ULONGLONG now = ::GetTickCount64();
    if (playing || popupVisible) {
        app.idleSinceTick_ = 0;  // 任何播放/交互都会重置空闲计时
        return;
    }
    if (app.idleSinceTick_ == 0) {
        app.idleSinceTick_ = now;
        return;
    }
    if (now - app.idleSinceTick_ < kIdleTrimDelayMs) return;
    if (app.lastTrimTick_ != 0 && now - app.lastTrimTick_ < kIdleTrimIntervalMs) return;
    app.lastTrimTick_ = now;
    TrimProcessMemory();
}

// 应用渲染器配置（直接传递 AppearanceConfig，无需逐字段拷贝）
void ApplyRendererSettings(AppContext& app) {
    if (!app.renderer || !app.config) return;
    Log("[CONFIG] ApplyRenderer: hl=%s nl=%s font=%s size=%d opacity=%.2f\n",
        app.config->Appearance().highlightColor.c_str(), app.config->Appearance().normalColor.c_str(),
        app.config->Appearance().fontFamily.c_str(), app.config->Appearance().fontSize,
        app.config->Appearance().normalOpacity);
    app.renderer->ApplySettings(app.config->Appearance());
    if (app.mediaCard) app.mediaCard->ApplySettings(app.config->Appearance());

    // 同步频谱采集参数（dB 区间、柱数）
    if (app.spectrumCapture) {
        const auto& a = app.config->Appearance();
        app.spectrumCapture->SetParams(a.spectrumDbCeil, a.spectrumDbFloor, a.spectrumNumBands);
    }
}

// 帧定时器处理：从 parser 取渲染状态并驱动 renderer
// 从 MsgWndProc 的 WM_TIMER / WM_FRAME_TICK 分支提取
void HandleFrameTick(AppContext& app) {
    try {
        // 首帧时间戳：供启动后一次性内存修剪计时
        if (app.firstFrameTick_ == 0) {
            app.firstFrameTick_ = ::GetTickCount64();
        }

        // ═══════ 性能监控：帧计数累加 ═══════
        // 仅在 debug 模式下累加（避免非 debug 模式下无意义的原子操作）
        if (app.config && app.config->Advanced().debugLog) {
            ++app.perfFrameCount_;
        }

        // ═══════ 帧渲染流程 ═══════
        // 1. 检测任务栏尺寸变化（含 APPBAR 自动隐藏鼠标进出检测）
        if (app.taskbarWindow) app.taskbarWindow->CheckResize();

        // 1.5 始终置顶开关同步到定位层（任务栏自动隐藏/全屏时仍显示歌词）
        const bool alwaysShow = app.config && app.config->Advanced().alwaysShowLyrics;
        if (app.taskbarWindow) app.taskbarWindow->SetAlwaysShowLyrics(alwaysShow);

        // 2. APPBAR 自动隐藏：窗口已隐藏时跳过渲染（避免 UpdateLayeredWindow 隐式显示导致闪烁）
        //    始终置顶模式下不跳过：歌词窗口保持在最后可见位置继续渲染
        if (app.taskbarWindow && app.taskbarWindow->IsAutoHideHidden() && !alwaysShow) {
            if (app.mediaCard) app.mediaCard->Hide();
            return;
        }

        // 2.5. 全屏检测防抖：由 FullscreenDetector 独立处理
        //    始终置顶模式下不启用隐藏
        if (app.taskbarWindow && app.config && !alwaysShow) {
            bool shouldHide = false;
            if (app.taskbarWindow->Fullscreen().Update(
                    !alwaysShow,
                    app.config->Advanced().debugLog,
                    shouldHide)) {
                app.taskbarWindow->SetFullscreenHidden(shouldHide);
                if (!shouldHide) {
                    // 退出全屏恢复时重定位，确保使用用户拖动的 dragOffset 而非清零
                    app.taskbarWindow->InvalidatePositionCache();
                    app.taskbarWindow->Reposition();
                }
            }

            // Shell 交互即时恢复：消费 forceDebounceReset 标志
            if (app.taskbarWindow->Fullscreen().ConsumeForceDebounceReset()) {
                if (app.config->Advanced().debugLog)
                    Log("[FullscreenDetect] debounce reset by external trigger (shell interaction)\n");
            }
        }

        // 2.55 始终置顶刚开启：清除开关关闭期间残留的全屏隐藏状态
        if (alwaysShow && app.taskbarWindow && app.taskbarWindow->IsFullscreenHidden()) {
            app.taskbarWindow->SetFullscreenHidden(false);
            app.taskbarWindow->InvalidatePositionCache();
            app.taskbarWindow->Reposition();
        }

        // 2.6. 全屏隐藏时跳过渲染（与 APPBAR 同理）
        if (app.taskbarWindow && app.taskbarWindow->IsFullscreenHidden() && !alwaysShow) {
            if (app.mediaCard) app.mediaCard->Hide();
            return;
        }

        // 3. 从歌词解析器获取当前应渲染的状态
        if (app.parser && app.renderer) {
            // 复用帧状态缓冲：主循环 60Hz 调用，反复构造/析构 RenderState
            //（约 10 个 std::string + 频谱向量）会持续产生堆分配/释放抖动
            RenderState& state = app.frameState_;
            app.parser->FillCurrentRenderState(state);

            // 3.1 集成频谱数据（纯音乐播放时使用）。
            // CopySpectrum 写入复用缓冲，未运行时内部会清空
            if (app.spectrumCapture) {
                app.spectrumCapture->CopySpectrum(
                    app.config ? app.config->Appearance().spectrumNumBands : 32,
                    state.spectrumBands);
            }
            if (app.spectrumCapture && app.spectrumCapture->IsRunning()) {
                // 频谱专用诊断：每秒记录一次状态，区分“纯音乐判定成功但采集为空”
                // 与“采集已有数据但渲染被配置/尺寸过滤”两类问题。
                if (app.config && app.config->Advanced().debugLog) {
                    static ULONGLONG lastSpectrumLog = 0;
                    const ULONGLONG nowSpectrumLog = ::GetTickCount64();
                    if (lastSpectrumLog == 0 || nowSpectrumLog - lastSpectrumLog >= 1000) {
                        float maxBand = 0.0f;
                        for (float v : state.spectrumBands) maxBand = (std::max)(maxBand, v);
                        Log("[Spectrum] frame: playing=%d lyrics=%d mode=%s bands=%zu max=%.4f\n",
                            (int)state.isPlaying, (int)state.hasLyrics,
                            app.config->Appearance().spectrumMode.c_str(),
                            state.spectrumBands.size(), maxBand);
                        lastSpectrumLog = nowSpectrumLog;
                    }
                }

                // 3.2 播放中但频谱无有效数据时提示采集线程重建会话
                //（进程树在激活时快照，开始播放后才启动的音频渲染进程
                //  需重新激活才能纳入捕获范围）
                if (state.isPlaying) {
                    bool hasSpectrum = false;
                    for (float v : state.spectrumBands) {
                        if (v > 0.01f) { hasSpectrum = true; break; }
                    }
                    if (!hasSpectrum) {
                        app.spectrumCapture->NotifyPlaybackActive();
                    }
                }
            }

            // 3. 附加 UI 状态（悬停/拖动，用于判断是否显示控制按钮）
            if (app.taskbarWindow) {
                state.isHovering = app.taskbarWindow->IsHovering();
                state.isDragging = app.taskbarWindow->IsDragging();
            }

            // 4. 检测任务栏方向切换：上/下共用横向位置配置，左/右共用纵向位置配置。
            const bool verticalTaskbar = app.taskbarWindow->IsVerticalTaskbar();
            if (app.config->SwitchTaskbarOrientation(verticalTaskbar)) {
                app.taskbarWindow->SetDragOffset(app.config->Position().offsetX,
                                                  app.config->Position().offsetY);
                app.taskbarWindow->InvalidatePositionCache();
                app.taskbarWindow->Reposition();
                app.config->Save();
            }
            // 左右侧任务栏仅使用单行歌词窗口；上/下侧恢复保存的显示模式。
            const std::string effectiveDisplayMode = verticalTaskbar
                ? "karaoke" : app.config->Appearance().displayMode;
            if (app.taskbarWindow->GetDisplayMode() != effectiveDisplayMode) {
                app.taskbarWindow->SetDisplayMode(effectiveDisplayMode);
                app.taskbarWindow->InvalidatePositionCache();
                app.taskbarWindow->Reposition();
            }
            // 同步方向到渲染器后执行渲染。
            app.renderer->SetVerticalTaskbar(verticalTaskbar);
            app.renderer->Render(state);

            // 4.1. 歌曲卡片：可见时每帧跟随任务栏位置并重绘（进度/悬停/拖动实时更新）
            if (app.mediaCard && app.mediaCard->IsVisible()) {
                app.mediaCard->RenderFrame(state, app.taskbarWindow->GetTaskbarInfo());
            }

            // 4.5. 卡片模式动态宽度：长歌词扩展，短歌词滞回缩回
            if (app.config->Appearance().displayMode == "card" &&
                app.config->Appearance().cardDynamicWidth &&
                state.hasLyrics && !state.currentLine.empty()) {
                const float newWidthDip = app.renderer->MeasureCardLyricsWidth(
                    state.currentLine, state.nextLine);
                const int newWidthInt = static_cast<int>(std::ceil(newWidthDip));
                const int currentDip = app.taskbarWindow->GetDynamicCardWidthDip();

                // 扩展：测量值更大时立即生效
                if (newWidthInt > currentDip) {
                    app.taskbarWindow->SetDynamicCardWidthDip(newWidthInt);
                    app.taskbarWindow->Reposition();
                    app.shrinkStartTick_ = 0;
                }
                // 缩回：测量值 ≤ 默认宽度（360 DIPs）且当前处于扩展状态
                // 连续 2 秒无长歌词后才缩回，避免短暂切换导致抖动
                else if (newWidthInt <= CARD_MIN_WIDTH_BASE_DP * 2 &&
                         currentDip > CARD_MIN_WIDTH_BASE_DP * 2) {
                    if (app.shrinkStartTick_ == 0) {
                        app.shrinkStartTick_ = ::GetTickCount64();
                    } else if (::GetTickCount64() - app.shrinkStartTick_ >= 2000) {
                        app.taskbarWindow->SetDynamicCardWidthDip(0);
                        app.taskbarWindow->Reposition();
                        app.shrinkStartTick_ = 0;
                    }
                } else {
                    app.shrinkStartTick_ = 0;
                }
            }

            // 5. 更新托盘提示文本（实时显示当前歌词）。
            // 仅在歌词行变化时才转换并调用 Shell_NotifyIcon，
            // 避免 60Hz 下每帧做 UTF-8→UTF-16 转换与 tooltip 更新
            if (app.tray && state.hasLyrics) {
                if (state.currentLine != app.lastTooltipLine_) {
                    auto tip = ToTooltipWide(state.currentLine);
                    if (!tip.empty()) {
                        app.tray->SetTooltip(tip);
                    }
                    app.lastTooltipLine_ = state.currentLine;
                }
            }

            // 5.5 空闲内存回收：长时间未播放且无高频绘制的弹出窗口时修剪工作集
            const bool popupVisible =
                (app.mediaCard && app.mediaCard->IsVisible()) ||
                (app.d2dSettingsWindow && app.d2dSettingsWindow->IsOpen());

            // 启动后 30 秒执行一次一次性修剪：DWrite 共享工厂首次初始化会按需
            // 映射本机全部已安装字体（数百台字体 = 数百 MB 的共享映射页，
            // 表现为任务管理器中启动瞬间 200MB+ 的峰值，随后自然衰减）。
            // 初始化完成后立即把这些冷映射页归还系统，之后由空闲回收路径接管。
            if (app.firstFrameTick_ != 0 && !app.startupTrimDone_ && !popupVisible) {
                if (::GetTickCount64() - app.firstFrameTick_ >= 30 * 1000) {
                    app.startupTrimDone_ = true;
                    TrimProcessMemory();
                }
            }

            UpdateIdleMemoryTrim(app, state.isPlaying, popupVisible);
        }

        // ═══════ 6. 性能监控：定期汇总输出到日志 ═══════
        // 仅在 debug 模式下启用，每 PERF_STATS_INTERVAL_MS 毫秒输出一次
        //   FPS=区间内帧数 / 区间秒数
        //   wsMsgRate=区间内 WS 消息数 / 区间秒数
        //   wsConn=当前 WebSocket 连接状态
        //   mem=进程工作集大小（MB）
        if (app.config && app.config->Advanced().debugLog) {
            const ULONGLONG nowTick = ::GetTickCount64();
            if (app.perfLastTick_ == 0) {
                app.perfLastTick_ = nowTick;
            } else if (nowTick - app.perfLastTick_ >= static_cast<ULONGLONG>(PERF_STATS_INTERVAL_MS)) {
                const double elapsedSec = static_cast<double>(nowTick - app.perfLastTick_) / 1000.0;
                const double fps = static_cast<double>(app.perfFrameCount_) / elapsedSec;
                const UINT wsMsgs = app.perfWsMsgCount_.exchange(0, std::memory_order_relaxed);
                const double wsMsgRate = static_cast<double>(wsMsgs) / elapsedSec;
                const int wsConn = app.wsClient ? (app.wsClient->IsConnected() ? 1 : 0) : -1;

                // 工作集（Working Set）大小，反映进程实际占用的物理内存。
                // 区分三类指标便于诊断内存来源：
                //   mem   = 总工作集（含共享映射页，如 DWrite 按需映射的全部字体文件）
                //   priv  = 专用工作集（进程独占的物理内存，任务管理器默认列）
                //   commit= 提交量（私有虚拟内存）
                double memMB = 0.0, privMB = 0.0, commitMB = 0.0;
                ProcessMemoryCountersEx2 pmc{};
                pmc.cb = sizeof(pmc);
                if (::GetProcessMemoryInfo(::GetCurrentProcess(),
                                           reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                                           sizeof(pmc))) {
                    memMB = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
                    privMB = static_cast<double>(pmc.PrivateWorkingSetSize) / (1024.0 * 1024.0);
                    commitMB = static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
                }

                Log("[PERF] FPS=%.1f wsMsgRate=%.1f/s wsConn=%d mem=%.1fMB priv=%.1fMB commit=%.1fMB\n",
                    fps, wsMsgRate, wsConn, memMB, privMB, commitMB);

                // 重置统计窗口
                app.perfFrameCount_ = 0;
                app.perfLastTick_ = nowTick;
            }
        }
    } catch (const std::exception& e) {
        Log("[CRASH] WM_TIMER exception: %s\n", e.what());
        // 恢复策略：尝试重置渲染器状态
        if (app.renderer) {
            try {
                app.renderer->Shutdown();
                if (app.taskbarWindow)
                    app.renderer->Initialize(app.taskbarWindow->GetHandle());
                Log("[RECOVER] Renderer reset succeeded\n");
            } catch (...) {
                Log("[FATAL] Renderer recovery failed, shutting down\n");
                app.running = false;
                ::PostQuitMessage(0);
            }
        }
    } catch (...) {
        Log("[CRASH] WM_TIMER unknown exception, shutting down\n");
        app.running = false;
        ::PostQuitMessage(0);
    }
}

// 悬停/拖动重绘请求处理（WM_RENDER_UPDATE）
void HandleRenderUpdate(AppContext& app) {
    try {
        // APPBAR 自动隐藏时跳过悬停重绘（始终置顶模式除外）
        if (app.taskbarWindow && !app.taskbarWindow->AlwaysShowLyrics() &&
            app.taskbarWindow->IsAutoHideHidden()) return;

        // 全屏隐藏时跳过悬停重绘（始终置顶模式除外）
        if (app.taskbarWindow && !app.taskbarWindow->AlwaysShowLyrics() &&
            app.taskbarWindow->IsFullscreenHidden()) return;

        if (app.parser && app.renderer && app.taskbarWindow) {
            auto state = app.parser->GetCurrentRenderState();
            state.isHovering = app.taskbarWindow->IsHovering();
            state.isDragging = app.taskbarWindow->IsDragging();
            app.renderer->Render(state);
        }
    } catch (const std::exception& e) {
        LogError("[RENDER_UPDATE] exception: %s\n", e.what());
    } catch (...) {
        LogError("[RENDER_UPDATE] unknown exception suppressed\n");
    }
}

} // namespace moekoe
