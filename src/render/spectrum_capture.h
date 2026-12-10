// SPDX-License-Identifier: Apache-2.0
// spectrum_capture.h - WASAPI loopback 音频频谱捕获（PIMPL）
#pragma once

#include "core/constants.h"

#include <atomic>
#include <memory>
#include <vector>

namespace moekoe {

class SpectrumCapture {
public:
    SpectrumCapture();
    ~SpectrumCapture();

    SpectrumCapture(const SpectrumCapture&) = delete;
    SpectrumCapture& operator=(const SpectrumCapture&) = delete;

    bool Start(int wsPort = constants::WEBSOCKET_LISTEN_PORT);
    void Stop();
    bool IsRunning() const { return running_.load(); }

    // 播放活动提示：主线程在播放中但频谱无数据时调用，
    // 触发采集线程重建会话（捕获激活之后才启动的音频渲染进程）
    void NotifyPlaybackActive();

    // 设置运行时频谱参数（dB 映射区间、内部频段数）
    void SetParams(float dbCeil, float dbFloor, int numBands);

    // 更新 MoeKoeMusic API 端口（1.7.2+ 由宿主下发的端点决定）
    void SetWsPort(int wsPort);

    // 返回归一化 [0,1] 的各频段幅度
    std::vector<float> GetSpectrum(int numBands = 32);

    // 同上，但写入调用方缓冲（复用容量；未运行时清空 out），供每帧调用的渲染主循环使用
    void CopySpectrum(int numBands, std::vector<float>& out);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<bool> running_{false};
};

} // namespace moekoe
