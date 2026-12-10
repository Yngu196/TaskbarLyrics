// SPDX-License-Identifier: Apache-2.0
// card_renderer.cpp - 卡片模式渲染（专辑封面 + 双行歌词布局）
#include "render/renderer.h"
#include "render/renderer_utils.h"
#include "core/constants.h"
#include "util/logger.h"
#include "util/math_utils.h"

#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>
#include <thread>

namespace moekoe {

namespace {

// 封面下载上限：超过此大小的响应直接拒绝，避免分配失控
constexpr DWORD kMaxCoverBytes = 8 * 1024 * 1024;

// 用 WinHTTP 直接下载到内存，取消标志在每个读取块检查。
// 返回是否成功；数据通过 out 参数移出。
bool DownloadCoverToMemory(const std::string& url,
                           const std::atomic<bool>& cancel,
                           std::vector<uint8_t>& out) {
    std::wstring wUrl(url.begin(), url.end());
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t scheme[16]{}, host[256]{}, path[2048]{};
    uc.lpszScheme = scheme; uc.dwSchemeLength = _countof(scheme);
    uc.lpszHostName = host; uc.dwHostNameLength = _countof(host);
    uc.lpszUrlPath = path; uc.dwUrlPathLength = _countof(path);
    if (!::WinHttpCrackUrl(wUrl.c_str(), 0, 0, &uc)) return false;
    if (uc.nScheme != INTERNET_SCHEME_HTTP && uc.nScheme != INTERNET_SCHEME_HTTPS) return false;

    HINTERNET session = ::WinHttpOpen(L"MoeKoeTaskbarLyrics/1.0",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return false;
    HINTERNET connect = ::WinHttpConnect(session, host, uc.nPort, 0);
    if (!connect) { ::WinHttpCloseHandle(session); return false; }

    std::wstring requestPath(path);
    if (uc.lpszExtraInfo && uc.dwExtraInfoLength > 0) {
        requestPath.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }
    HINTERNET request = ::WinHttpOpenRequest(connect, L"GET", requestPath.c_str(),
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
    if (!request) {
        ::WinHttpCloseHandle(connect); ::WinHttpCloseHandle(session); return false;
    }

    bool ok = false;
    do {
        if (!::WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                  WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) break;
        if (!::WinHttpReceiveResponse(request, nullptr)) break;

        DWORD status = 0;
        DWORD bufSize = sizeof(status);
        if (!::WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                   WINHTTP_HEADER_NAME_BY_INDEX, &status, &bufSize, WINHTTP_NO_HEADER_INDEX)) break;
        if (status != 200) break;

        DWORD contentLen = 0;
        bufSize = sizeof(contentLen);
        if (::WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                                  WINHTTP_HEADER_NAME_BY_INDEX, &contentLen, &bufSize, WINHTTP_NO_HEADER_INDEX) &&
            contentLen > kMaxCoverBytes) break;

        std::vector<uint8_t> data;
        if (contentLen > 0) data.reserve(contentLen);
        DWORD totalRead = 0;
        for (;;) {
            if (cancel.load(std::memory_order_acquire)) break;
            DWORD available = 0;
            if (!::WinHttpQueryDataAvailable(request, &available) || available == 0) break;
            if (totalRead + available > kMaxCoverBytes) { available = kMaxCoverBytes - totalRead; }
            const size_t oldSize = data.size();
            data.resize(oldSize + available);
            DWORD read = 0;
            if (!::WinHttpReadData(request, data.data() + oldSize, available, &read)) {
                data.resize(oldSize);
                break;
            }
            data.resize(oldSize + read);
            totalRead += read;
            if (read == 0) break;
        }
        if (cancel.load(std::memory_order_acquire)) break;
        if (!data.empty()) { out = std::move(data); ok = true; }
    } while (false);

    ::WinHttpCloseHandle(request);
    ::WinHttpCloseHandle(connect);
    ::WinHttpCloseHandle(session);
    return ok;
}

} // namespace

using renderer_utils::Utf8ToWide;
using renderer_utils::Utf8ToWideBuffer;
using renderer_utils::FirstUtf8CharAsWide;
using renderer_utils::GetCurrentTimeSeconds;

// ═══════════════════════════════════════
// 卡片歌词宽度测量（动态宽度功能）
// ═══════════════════════════════════════
float TaskbarRenderer::MeasureCardLyricsWidth(const std::string& curLine,
                                               const std::string& nextLine) const {
    if (!cardCurrentFormat_ || !cardNextFormat_ || !dwriteFactory_) return 0.0f;

    const float dpiScale = static_cast<float>(dpi_) / 96.0f;
    const float coverSizePx = static_cast<float>(settings_.coverSize) * dpiScale;
    const float gapPx = static_cast<float>(settings_.cardGap) * dpiScale;
    const float padding = constants::TEXT_PADDING_X * dpiScale;

    // 结果缓存：主循环在"卡片 + 动态宽度"模式下每帧调用本函数，
    // 仅在文本或任一布局参数变化时才重新创建 TextLayout 测量
    //（此前每帧创建 2 个 IDWriteTextLayout + 2 次字符串转换）。
    MeasureCache& mc = measureCache_;
    IDWriteTextFormat* const curFormat = cardCurrentFormat_.Get();
    IDWriteTextFormat* const nextFormat = cardNextFormat_.Get();
    if (mc.valid &&
        mc.curFormat == curFormat && mc.nextFormat == nextFormat &&
        mc.dpi == static_cast<float>(dpi_) &&
        mc.coverSize == coverSizePx && mc.gap == gapPx && mc.padding == padding &&
        mc.enableCover == settings_.enableCover &&
        mc.curLine == curLine && mc.nextLine == nextLine) {
        return mc.result;
    }

    auto measureLine = [this](const std::wstring& line, IDWriteTextFormat* format) -> float {
        if (line.empty() || !format) return 0.0f;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        HRESULT hr = dwriteFactory_->CreateTextLayout(
            line.c_str(), static_cast<UINT32>(line.size()),
            format, 10000.0f, 10000.0f, layout.GetAddressOf());
        if (FAILED(hr) || !layout) return 0.0f;
        DWRITE_TEXT_METRICS metrics = {};
        layout->GetMetrics(&metrics);
        return metrics.width;  // 物理像素（TextFormat 字体大小已含 dpiScale）
    };

    std::wstring curW = Utf8ToWide(curLine);
    std::wstring nextW = Utf8ToWide(nextLine);

    float curWidthPx = measureLine(curW, cardCurrentFormat_.Get());
    float nextWidthPx = measureLine(nextW, cardNextFormat_.Get());

    float maxTextWidthPx = std::max(curWidthPx, nextWidthPx);
    // 总宽 = 左内边距 + [封面 + 间距] + 文本 + 右内边距
    float coverPart = settings_.enableCover ? (coverSizePx + gapPx) : 0.0f;
    float totalPx = padding * 2.0f + coverPart + maxTextWidthPx;

    // 返回 DIP 单位（调用方使用 DIP）
    float result = maxTextWidthPx > 0.0f ? (totalPx / dpiScale) : 0.0f;

    mc = MeasureCache{};
    mc.curLine = curLine;
    mc.nextLine = nextLine;
    mc.curFormat = curFormat;
    mc.nextFormat = nextFormat;
    mc.dpi = static_cast<float>(dpi_);
    mc.coverSize = coverSizePx;
    mc.gap = gapPx;
    mc.padding = padding;
    mc.enableCover = settings_.enableCover;
    mc.result = result;
    mc.valid = true;
    return result;
}

// 卡片背景：毛玻璃封面 + 半透明主题色叠加。
// 供有歌词（RenderCardStyle / RenderCardStyleVertical）与纯音乐分支共用，
// 确保两种场景下背景效果一致。
void TaskbarRenderer::DrawCardBackground() {
    if (settings_.cardBackgroundMode != "transparent" && cardBackgroundBrush_) {
        const float dpiScale = static_cast<float>(dpi_) / 96.0f;
        D2D1_RECT_F bgRect = D2D1::RectF(0.0f, 0.0f,
            static_cast<float>(width_), static_cast<float>(height_));
        D2D1_ROUNDED_RECT bgRR = D2D1::RoundedRect(bgRect,
            constants::CARD_COVER_RADIUS_DP * dpiScale,
            constants::CARD_COVER_RADIUS_DP * dpiScale);
        if (blurredBgBrush_ && blurredBgBitmapW_ > 0.0f) {
            float sx = static_cast<float>(width_) / blurredBgBitmapW_;
            float sy = static_cast<float>(height_) / blurredBgBitmapW_;
            blurredBgBrush_->SetTransform(D2D1::Matrix3x2F::Scale(sx, sy));
            blurredBgBrush_->SetOpacity(constants::COVER_BLUR_BG_ALPHA);
            renderTarget_->FillRoundedRectangle(bgRR, blurredBgBrush_.Get());
            blurredBgBrush_->SetOpacity(1.0f);
            blurredBgBrush_->SetTransform(D2D1::Matrix3x2F::Identity());
        }
        cardBackgroundBrush_->SetOpacity(constants::COVER_THEME_ALPHA);
        renderTarget_->FillRoundedRectangle(bgRR, cardBackgroundBrush_.Get());
        cardBackgroundBrush_->SetOpacity(1.0f);
    }
}

void TaskbarRenderer::RenderCardStyle(const RenderState& state,
                                      const CardScrollInfo& curScroll,
                                      const CardScrollInfo& nextScroll) {
    const float dpiScale = static_cast<float>(dpi_) / 96.0f;
    const float coverSize = static_cast<float>(settings_.coverSize) * dpiScale;
    const float gap = static_cast<float>(settings_.cardGap) * dpiScale;
    const float paddingX = constants::TEXT_PADDING_X * dpiScale;
    const bool showCover = settings_.enableCover;
    const float coverOffsetPx = static_cast<float>(settings_.coverOffsetX) * dpiScale;

    // ═════ P1-①+P1-④: 卡片背景（柔焦封面 + 主题色叠加） ═════
    DrawCardBackground();

    // ═════ 1. 绘制封面（左侧） ═════
    if (showCover) {
        wchar_t fallback = FirstUtf8CharAsWide(state.songName);
        DrawCoverArt(state.coverArtUrl, fallback, paddingX + coverOffsetPx,
                     (static_cast<float>(height_) - coverSize) / 2.0f, coverSize);
    }

    // ═════ 2. 绘制双行歌词（封面右侧，无卡拉OK逐字效果） ═════
    const float lyricsX = showCover ? (paddingX + coverSize + gap) : paddingX;
    const float lyricsWidth = static_cast<float>(width_) - lyricsX - paddingX;

    if (lyricsWidth <= 10.0f) return;

    // 复用缓冲转换（卡片模式每帧调用，避免临时 wstring 的堆分配）
    Utf8ToWideBuffer(wideBuf1_, state.currentLine);
    Utf8ToWideBuffer(wideBuf2_, state.nextLine);
    const std::wstring& curW = wideBuf1_;
    const std::wstring& nextW = wideBuf2_;
    const float h = static_cast<float>(height_);
    const float halfH = h * 0.50f;

    if (cardAnimState_ == CardAnimState::Animating && cardAnimProgress_ > 0.001f
        && cardAnimProgress_ < 1.0f) {
        // ═════ 动画中：双轨淡入淡出 + 位移 ═════
        //
        // 设计：新旧歌词分别绘制在两个"轨道"上：
        //   旧轨道：向上位移 -halfH + 淡出 alpha 1→0
        //   新轨道：从下方 halfH 处位移滑入 0 + 淡入 alpha 0→1
        //
        // 两条轨道有独立的位移/透明度曲线，中间有自然"过渡"，
        // 不会出现生硬的卷轴切变感。

        const float t = cardAnimProgress_;

        // 旧轨道：位移 0→-halfH（向上滑出，线性更快离开）；透明度 (1-t)² 快淡出
        const float upOffset = -t * halfH;
        const float fadeOutAlpha = std::max(0.0f, (1.0f - t) * (1.0f - t));

        // 新轨道：位移 halfH→0（从下方滑入）；透明度 0→1
        const float inOffset = (1.0f - math::EaseOutBack(t)) * halfH;
        const float fadeInAlpha = math::EaseOutCubic(std::min(t / 0.85f, 1.0f));

        // 旧当前行直接消失（无淡出动画），无需转换
        Utf8ToWideBuffer(wideBuf3_, cardPrevNextLine_);
        const std::wstring& oldNextW = wideBuf3_;

        // ── 裁剪到歌词区域，避免文本溢出 ──
        D2D1_RECT_F clipRect = D2D1::RectF(lyricsX, 0.0f, lyricsX + lyricsWidth, h);
        renderTarget_->PushAxisAlignedClip(clipRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        // ═════ 旧轨道（仅保留旧下一行：向上滑入当前行位置 + 淡出） ═════
        // 旧当前行直接消失（无淡出动画），避免同位置出现两行文字的重影
        const float vNudgeCur = 4.0f * dpiScale;
        const float vNudgeNext = 2.0f * dpiScale;
        if (!oldNextW.empty()) {
            DrawCardLyricsSingle(oldNextW, lyricsX, halfH - vNudgeNext, lyricsWidth,
                                 upOffset, fadeOutAlpha,
                                 /*isCurrent=*/false);
        }

        // ═════ 新轨道（从下方滑入 + 淡入） ═════
        if (!curW.empty()) {
            DrawCardLyricsSingle(curW, lyricsX, vNudgeCur, lyricsWidth,
                                 inOffset, fadeInAlpha,
                                 /*isCurrent=*/true,
                                 state.showSongInfo ? highlightBrush_.Get() : nullptr,
                                 curScroll.offset, curScroll.layout,
                                 state.progress, settings_.enableKaraoke);
        }
        if (!nextW.empty()) {
            DrawCardLyricsSingle(nextW, lyricsX, halfH - vNudgeNext, lyricsWidth,
                                 inOffset, fadeInAlpha,
                                 /*isCurrent=*/false,
                                 state.showSongInfo ? highlightBrush_.Get() : nullptr,
                                 nextScroll.offset, nextScroll.layout);
        }

        renderTarget_->PopAxisAlignedClip();
    } else {
        // ═════ 非动画状态：正常双行绘制 ═════
        DrawCardLyrics(curW, nextW, lyricsX, 0.0f, lyricsWidth, 0.0f, 1.0f,
                       1.0f, 1.0f,
                       state.showSongInfo ? highlightBrush_.Get() : nullptr,
                       curScroll, nextScroll,
                       state.progress);
    }
}

// ═══════════════════════════════════════
// 垂直任务栏卡片模式：堆叠式布局
// ═══════════════════════════════════════
//
// 窗口窄而高（~180px 宽），水平并排的封面+歌词放不下。
// 改为垂直堆叠：
//   ┌──────────────┐
//   │   [封面]     │  ← 居中，缩小
//   │              │
//   │ 当前行歌词   │  ← 居中单行
//   │ 下一行歌词   │  ← 居中单行（灰色小字）
//   └──────────────┘

void TaskbarRenderer::RenderCardStyleVertical(const RenderState& state) {
    const float dpiScale = static_cast<float>(dpi_) / 96.0f;
    const float paddingX = constants::TEXT_PADDING_X * 0.5f * dpiScale;  // 窄窗口减小左右边距
    const float w = static_cast<float>(width_);
    const float h = static_cast<float>(height_);
    const bool showCover = settings_.enableCover;
    const float coverOffsetPx = static_cast<float>(settings_.coverOffsetX) * dpiScale;

    // 封面尺寸：缩小以适应窄窗口
    const float coverSize = std::min(
        static_cast<float>(settings_.coverSize) * dpiScale * 0.8f,
        w - paddingX * 2.0f);

    // ═════ P1-①+P1-④: 绘制卡片背景（柔焦封面 + 主题色叠加） ═════
    // 纯透明模式下由 DrawCardBackground 内部跳过
    DrawCardBackground();

    // ═════ 1. 封面（居中顶部） ═════
    if (showCover) {
        wchar_t fallback = FirstUtf8CharAsWide(state.songName);
        const float coverX = (w - coverSize) / 2.0f + coverOffsetPx;
        const float coverY = paddingX;
        DrawCoverArt(state.coverArtUrl, fallback, coverX, coverY, coverSize);
    }

    // ═════ 2. 歌词文本（封面下方，居中对齐） ═════
    const float lyricsTop = showCover ? (paddingX + coverSize + paddingX * 0.5f) : paddingX;
    const float lyricsWidth = w - paddingX * 2.0f;

    if (lyricsWidth <= 10.0f) return;

    // 复用缓冲转换（每帧调用）
    Utf8ToWideBuffer(wideBuf1_, state.currentLine);
    Utf8ToWideBuffer(wideBuf2_, state.nextLine);
    const std::wstring& curW = wideBuf1_;
    const std::wstring& nextW = wideBuf2_;

    // 垂直布局的剩余空间位于封面下方。不能复用 DrawCardLyrics：该函数按
    // 整个窗口高度的 1/2 分行，lyricsTop 非零时第二行会被推到窗口外。
    const float lyricsBottom = std::max(lyricsTop, h - paddingX);
    const float lyricsMid = lyricsTop + (lyricsBottom - lyricsTop) * 0.5f;
    auto drawVerticalLine = [this, paddingX, w](const std::wstring& line,
                                                float top, float bottom,
                                                bool isCurrent, float alpha) {
        if (line.empty() || alpha <= 0.001f) return;
        IDWriteTextFormat* format = isCurrent ? cardCurrentFormat_.Get() : cardNextFormat_.Get();
        // 下一行与未唱部分同为普通歌词颜色（原样绘制）
        ID2D1SolidColorBrush* brush = cardCurrentBrush_.Get();
        if (!format || !brush) return;

        const float dpiScale = static_cast<float>(dpi_) / 96.0f;
        const float offsetY = (isCurrent ? static_cast<float>(settings_.cardLine1OffsetY)
                                         : static_cast<float>(settings_.cardLine2OffsetY)) * dpiScale;
        const D2D1_COLOR_F original = brush->GetColor();
        D2D1_COLOR_F faded = original;
        faded.a = std::clamp(original.a * alpha, 0.0f, 1.0f);
        brush->SetColor(faded);
        const D2D1_RECT_F rect = D2D1::RectF(paddingX, top + offsetY,
                                               w - paddingX, bottom + offsetY);
        renderTarget_->PushAxisAlignedClip(
            D2D1::RectF(paddingX, top, w - paddingX, bottom),
            D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        renderTarget_->DrawTextW(line.c_str(), static_cast<UINT32>(line.size()), format, rect, brush);
        renderTarget_->PopAxisAlignedClip();
        brush->SetColor(original);
    };

    // 动画处理：垂直模式下仅使用淡入淡出（不做位移，避免在窄窗口中跳动）
    if (cardAnimState_ == CardAnimState::Animating && cardAnimProgress_ > 0.001f
        && cardAnimProgress_ < 1.0f) {

        const float t = cardAnimProgress_;
        const float fadeOutAlpha = std::max(0.0f, (1.0f - t) * (1.0f - t));
        const float fadeInAlpha = math::EaseOutCubic(std::min(t / 0.85f, 1.0f));

        Utf8ToWideBuffer(wideBuf3_, cardPrevCurrentLine_);
        const std::wstring& oldCurW = wideBuf3_;
        Utf8ToWideBuffer(wideBuf4_, cardPrevNextLine_);
        const std::wstring& oldNextW = wideBuf4_;

        // 旧内容淡出；新内容在原位置淡入，避免窄窗口中的位移动画越界。
        drawVerticalLine(oldCurW, lyricsTop, lyricsMid, true, fadeOutAlpha);
        if (!oldNextW.empty()) {
            drawVerticalLine(oldNextW, lyricsMid, lyricsBottom, false, fadeOutAlpha);
        }

        // 新内容淡入
        drawVerticalLine(curW, lyricsTop, lyricsMid, true, fadeInAlpha);
        drawVerticalLine(nextW, lyricsMid, lyricsBottom, false, fadeInAlpha);
    } else {
        // 非动画状态：正常绘制
        drawVerticalLine(curW, lyricsTop, lyricsMid, true, 1.0f);
        drawVerticalLine(nextW, lyricsMid, lyricsBottom, false, 1.0f);
    }
}

void TaskbarRenderer::DrawCoverArt(const std::string& url, wchar_t fallbackChar,
                                    float x, float y, float size) {
    if (!renderTarget_ || size <= 0.0f) return;

    // 圆角半径：coverCornerRadius 百分比 → 实际像素
    // 0% = 正方形 (0px), 100% = 圆形 (size/2)
    const float radiusPercent = std::clamp(static_cast<float>(settings_.coverCornerRadius), 0.0f, 100.0f);
    const float radius = (radiusPercent / 100.0f) * (size / 2.0f);

    // ═════ 异步下载封面图到内存（无磁盘 I/O） ═════
    // URL 变更时启动后台线程下载到 std::vector<uint8_t>，通过 atomic swap 交给渲染线程。
    // 使用代际计数器 coverDownloadGen 解决切歌时旧下载未完成导致新封面被跳过的竞态：
    // URL 变化时 gen++，下载线程完成后比对 gen——不匹配则丢弃过期结果。
    if (!url.empty() && url != cachedCoverUrl_) {
        // 同一时刻只保留一个下载任务。旧任务收到取消信号并回收后，
        // 才启动新任务，避免快速切歌累积 detached 线程。
        coverCtx_->CancelAndJoin();
        coverCtx_->cancelRequested.store(false, std::memory_order_release);
        cachedCoverUrl_ = url;
        d2dCoverBitmap_.Reset();       // 立即清除旧位图，切歌瞬间显示兜底符号
        coverFadingIn_ = false;        // 重置 fade-in 状态，下次封面到位时重新触发
        coverFadeAlpha_ = 1.0f;
        // 像素缓存对应的是上一首歌的封面，一并释放
        coverCache_ = CoverPixelCache{};
        {
            // 排空无锁队列中可能残留的旧封面数据
            std::vector<uint8_t> stale;
            while (coverCtx_->pendingCoverQueue.try_dequeue(stale)) { }
        }
        coverCtx_->coverLoadInProgress.store(true, std::memory_order_relaxed);

        int gen = ++coverCtx_->coverDownloadGen;  // 递增代际，使可能还在跑的旧下载失效
        std::string targetUrl = url;
        // 捕获 shared_ptr<CoverDownloadCtx> 副本与 debugLog 快照，
        // detached 线程不再依赖 this——renderer 析构后仍可安全访问队列与状态。
        std::shared_ptr<CoverDownloadCtx> ctx = coverCtx_;
        bool debugLog = debugLog_;
        std::thread downloadWorker([ctx, targetUrl, gen, debugLog]() {
            // 超时回收后旧下载线程可能晚于新下载结束；只能由当前代际
            // 修改 in-progress 状态，避免旧线程误把新下载标记为完成。
            const auto finishIfCurrent = [&ctx, gen]() {
                if (ctx->coverDownloadGen.load(std::memory_order_acquire) == gen) {
                    ctx->coverLoadInProgress.store(false, std::memory_order_release);
                }
            };
            // 直接下载到内存，无临时文件与磁盘 IO
            std::vector<uint8_t> data;
            const bool ok = DownloadCoverToMemory(targetUrl, ctx->cancelRequested, data);

            // 代际校验：若期间又切歌（gen != ctx->coverDownloadGen），丢弃过期下载结果
            int curGen = ctx->coverDownloadGen.load(std::memory_order_relaxed);
            if (gen != curGen) {
                finishIfCurrent();
                if (debugLog) Log("[COVER] Discard stale download (gen=%d, cur=%d)\n", gen, curGen);
                return;
            }

            if (ok && !data.empty()) {
                // 通过无锁队列将封面数据发送给渲染线程（move 语义，零拷贝）
                ctx->pendingCoverQueue.enqueue(std::move(data));
            }

            finishIfCurrent();
            if (debugLog) Log("[COVER] Download %s, url='%.60s'\n",
                ok ? "OK" : "FAIL", targetUrl.c_str());
        });
        {
            std::lock_guard<std::mutex> lock(coverCtx_->workerMutex);
            coverCtx_->worker = std::move(downloadWorker);
        }
    }

    // ═════ 消费后台下载结果：从内存直接解码 ═════
    std::vector<uint8_t> data;
    coverCtx_->pendingCoverQueue.try_dequeue(data);
    if (!data.empty()) {

        // 通过 IWICStream::InitializeFromMemory 直接从内存解码，消除磁盘 I/O
        Microsoft::WRL::ComPtr<IWICStream> stream;
        HRESULT hr = wicFactory_->CreateStream(stream.GetAddressOf());
        if (SUCCEEDED(hr)) {
            hr = stream->InitializeFromMemory(data.data(), static_cast<DWORD>(data.size()));
        }

        Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
        if (SUCCEEDED(hr)) {
            hr = wicFactory_->CreateDecoderFromStream(
                stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad,
                decoder.GetAddressOf());
        }

        if (SUCCEEDED(hr)) {
            Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
            hr = decoder->GetFrame(0, frame.GetAddressOf());
            if (SUCCEEDED(hr)) {
                Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
                hr = wicFactory_->CreateBitmapScaler(scaler.GetAddressOf());
                if (SUCCEEDED(hr)) {
                    // 获取原始图片尺寸，计算等比例缩放目标尺寸
                    UINT srcW = 0, srcH = 0;
                    frame->GetSize(&srcW, &srcH);
                    UINT targetSize = static_cast<UINT>(std::ceil(size));
                    UINT scaleW = targetSize, scaleH = targetSize;
                    if (srcW > 0 && srcH > 0) {
                        double srcAspect = static_cast<double>(srcW) / static_cast<double>(srcH);
                        if (srcAspect > 1.0001) {
                            // 宽图：宽度撑满，高度按比例
                            scaleH = static_cast<UINT>(std::max(1.0, targetSize / srcAspect));
                        } else if (srcAspect < 0.9999) {
                            // 高图：高度撑满，宽度按比例
                            scaleW = static_cast<UINT>(std::max(1.0, targetSize * srcAspect));
                        }
                    }
                    hr = scaler->Initialize(frame.Get(), scaleW, scaleH,
                                            WICBitmapInterpolationModeHighQualityCubic);
                    if (SUCCEEDED(hr)) {
                        // 将缩放后的图像转换为 BGRA 像素数据
                        Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
                        hr = wicFactory_->CreateFormatConverter(converter.GetAddressOf());
                        if (SUCCEEDED(hr)) {
                            hr = converter->Initialize(
                                scaler.Get(),
                                GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone,
                                nullptr, 0.0,
                                WICBitmapPaletteTypeCustom);
                            if (SUCCEEDED(hr)) {
                                UINT w = 0, h = 0;
                                converter->GetSize(&w, &h);
                                const UINT stride = w * 4; // BGRA = 4 bytes/pixel
                                const UINT bufSize = stride * h;

                                // 解码结果直接写入封面像素缓存（渲染目标无关）：
                                // 之后窗口尺寸变化 / 设置变更导致渲染目标重建时，
                                // 可直接据此重建位图，无需重新下载 + 解码原图。
                                std::vector<BYTE>& pixels = coverCache_.pixels;
                                pixels.assign(static_cast<size_t>(bufSize), 0);
                                hr = converter->CopyPixels(nullptr, stride,
                                                          static_cast<UINT>(pixels.size()),
                                                          pixels.data());
                                if (SUCCEEDED(hr)) {
                                    // 直接用像素数据创建 D2D Bitmap（与 renderTarget_ 同域）
                                    D2D1_BITMAP_PROPERTIES bp = {};
                                    bp.pixelFormat.format = DXGI_FORMAT_B8G8R8A8_UNORM;
                                    bp.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
                                    // 位图 DPI 设为 96（基准值），使像素尺寸与 DIP 1:1 对应。
                                    // 渲染目标使用默认 96 DPI（不调用 SetDpi），因此 1 DIP = 1 物理像素。
                                    // 此处 w/h 已是物理像素值，绘制矩形也使用物理像素坐标，
                                    // 设为 dpi_（>96）会导致 D2D 将位图解释为比实际更小的 DIPs，
                                    // 造成 FillRoundedRectangle 时位图区域不足，边缘像素被 CLAMP 拉伸。
                                    bp.dpiX = 96.0f;
                                    bp.dpiY = 96.0f;

                                    hr = renderTarget_->CreateBitmap(
                                        D2D1::SizeU(w, h),
                                        pixels.data(),
                                        stride,
                                        &bp,
                                        d2dCoverBitmap_.GetAddressOf());
                                    // 像素已成功解码，记录缓存尺寸（位图创建失败时也可据此重试重建）
                                    coverCache_.width = w;
                                    coverCache_.height = h;

                                    // ═════ P1-①: 从封面像素提取主色调（色相桶投票） ═════
                                    // 缩略采样：每 4px 一个样本，减少 CPU 开销。
                                    // 仅对不透明的像素参与投票（alpha < 128 的透明像素跳过）。
                                    // 结果经过欠饱和处理后存入 coverThemeColor_，供卡片背景使用。
                                    {
                                        const int step = 4;
                                        struct HueBucket { float r, g, b, weight; int count; } buckets[12] = {};
                                        for (UINT py = 0; py < h; py += step) {
                                            const BYTE* row = pixels.data() + py * stride;
                                            for (UINT px = 0; px < w; px += step) {
                                                const BYTE* p = row + px * 4;
                                                if (p[3] < 128) continue;  // 跳过透明像素
                                                float rf = p[2] / 255.0f;  // B=0, G=1, R=2 (BGRA)
                                                float gf = p[1] / 255.0f;
                                                float bf = p[0] / 255.0f;
                                                float maxC = std::max({rf, gf, bf});
                                                float minC = std::min({rf, gf, bf});
                                                float delta = maxC - minC;
                                                float sat = (maxC > 0.001f) ? delta / maxC : 0.0f;
                                                float val = maxC;
                                                float weight = sat * val;
                                                if (weight < 0.05f) continue;  // 跳过近灰色像素
                                                float hue = 0.0f;
                                                if (delta > 0.001f) {
                                                    if (maxC == rf)       hue = 60.0f * fmodf((gf - bf) / delta + 6.0f, 6.0f);
                                                    else if (maxC == gf)  hue = 60.0f * ((bf - rf) / delta + 2.0f);
                                                    else                  hue = 60.0f * ((rf - gf) / delta + 4.0f);
                                                }
                                                int bin = static_cast<int>(hue / 30.0f) % 12;
                                                buckets[bin].r += rf * weight;
                                                buckets[bin].g += gf * weight;
                                                buckets[bin].b += bf * weight;
                                                buckets[bin].weight += weight;
                                                buckets[bin].count++;
                                            }
                                        }
                                        int bestBin = 0;
                                        float bestWeight = 0.0f;
                                        for (int i = 0; i < 12; ++i) {
                                            if (buckets[i].weight > bestWeight) {
                                                bestWeight = buckets[i].weight;
                                                bestBin = i;
                                            }
                                        }
                                        auto& b = buckets[bestBin];
                                        if (b.weight > 0.001f) {
                                            // 欠饱和处理：将饱和度降低 50%，避免背景过于鲜艳
                                            float avgR = std::max(0.0f, std::min(1.0f, b.r / b.weight));
                                            float avgG = std::max(0.0f, std::min(1.0f, b.g / b.weight));
                                            float avgB = std::max(0.0f, std::min(1.0f, b.b / b.weight));
                                            // 与中灰混合以降低饱和度
                                            const float gray = 0.5f;
                                            const float desat = 0.5f;
                                            coverThemeColor_ = D2D1::ColorF(
                                                avgR + (gray - avgR) * desat,
                                                avgG + (gray - avgG) * desat,
                                                avgB + (gray - avgB) * desat,
                                                1.0f);
                                        } else {
                                            coverThemeColor_ = D2D1::ColorF(0.45f, 0.45f, 0.50f, 1.0f);
                                        }
                                        if (cardBackgroundBrush_) {
                                            cardBackgroundBrush_->SetColor(coverThemeColor_);
                                        }
                                        coverCache_.theme = coverThemeColor_;
                                        if (debugLog_) Log("[COVER] Theme extracted: RGB(%.2f,%.2f,%.2f) bin=%d\n",
                                            coverThemeColor_.r, coverThemeColor_.g, coverThemeColor_.b, bestBin);
                                    }

                                    if (debugLog_) Log("[COVER] D2D bitmap via pixels: hr=0x%08X, bitmap=%d size=%ux%u\n",
                                        hr, d2dCoverBitmap_ ? 1 : 0, w, h);

                                    // ═════ P1-②: 触发封面 fade-in 动画 ═════
                                    // 新封面位图刚刚创建完成，启动 fade-in 过渡。
                                    coverFadingIn_ = true;
                                    coverFadeStartTime_ = static_cast<double>(GetTickCount64());
                                    coverFadeAlpha_ = 0.0f;

                                    // ═════ P1-④: 创建柔焦背景 ═════
                                    // 将封面缩放到 32×32 小尺寸 → D2D 位图画刷 → 拉伸铺满卡片
                                    // 利用双线性插值产生自然柔焦效果，无需 D2D 1.1。
                                    // 小图像素同时写入 coverCache_.blurPixels，供渲染目标重建后直接复用。
                                    blurredCoverBg_.Reset();
                                    blurredBgBrush_.Reset();
                                    blurredBgBitmapW_ = 0.0f;
                                    {
                                        Microsoft::WRL::ComPtr<IWICBitmapScaler> blurScaler;
                                        hr = wicFactory_->CreateBitmapScaler(blurScaler.GetAddressOf());
                                        if (SUCCEEDED(hr)) {
                                            hr = blurScaler->Initialize(
                                                frame.Get(),
                                                constants::COVER_BLUR_SAMPLE_SIZE,
                                                constants::COVER_BLUR_SAMPLE_SIZE,
                                                WICBitmapInterpolationModeHighQualityCubic);
                                        }
                                        Microsoft::WRL::ComPtr<IWICFormatConverter> blurConverter;
                                        if (SUCCEEDED(hr)) {
                                            hr = wicFactory_->CreateFormatConverter(blurConverter.GetAddressOf());
                                            if (SUCCEEDED(hr)) {
                                                hr = blurConverter->Initialize(
                                                    blurScaler.Get(),
                                                    GUID_WICPixelFormat32bppPBGRA,
                                                    WICBitmapDitherTypeNone,
                                                    nullptr, 0.0,
                                                    WICBitmapPaletteTypeCustom);
                                            }
                                        }
                                        if (SUCCEEDED(hr)) {
                                            UINT bw = 0, bh = 0;
                                            blurConverter->GetSize(&bw, &bh);
                                            const UINT bStride = bw * 4;
                                            coverCache_.blurPixels.assign(static_cast<size_t>(bStride) * bh, 0);
                                            hr = blurConverter->CopyPixels(nullptr, bStride,
                                                                          static_cast<UINT>(coverCache_.blurPixels.size()),
                                                                          coverCache_.blurPixels.data());
                                            if (SUCCEEDED(hr)) {
                                                hr = renderTarget_->CreateBitmap(
                                                    D2D1::SizeU(bw, bh),
                                                    coverCache_.blurPixels.data(),
                                                    bStride,
                                                    &bp,
                                                    blurredCoverBg_.GetAddressOf());
                                                if (SUCCEEDED(hr)) {
                                                    coverCache_.blurWidth = bw;
                                                    coverCache_.blurHeight = bh;
                                                }
                                            }
                                        }
                                        if (SUCCEEDED(hr) && blurredCoverBg_) {
                                            blurredBgBitmapW_ = blurredCoverBg_->GetSize().width;
                                            renderTarget_->CreateBitmapBrush(
                                                blurredCoverBg_.Get(),
                                                D2D1::BitmapBrushProperties(
                                                    D2D1_EXTEND_MODE_CLAMP,
                                                    D2D1_EXTEND_MODE_CLAMP,
                                                    D2D1_BITMAP_INTERPOLATION_MODE_LINEAR),
                                                D2D1::BrushProperties(
                                                    1.0f,
                                                    D2D1::Matrix3x2F::Identity()),
                                                blurredBgBrush_.GetAddressOf());
                                        } else {
                                            // 柔焦背景不可用：不留半成品像素
                                            coverCache_.blurPixels.clear();
                                            coverCache_.blurPixels.shrink_to_fit();
                                            coverCache_.blurWidth = coverCache_.blurHeight = 0;
                                            blurredCoverBg_.Reset();
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // ═════ 绘制 ═════
    // 驱动封面 fade-in 进度（每帧调用，动画完成后自动跳过）
    UpdateCoverFade();

    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
        D2D1::RectF(x, y, x + size, y + size), radius, radius);

    if (d2dCoverBitmap_) {
        // 有封面位图：使用圆角矩形几何裁剪 + DrawBitmap 绘制，
        // 替代 BitmapBrush+FillRoundedRectangle 以避免画笔原点错位问题。
        // BitmapBrush 默认从 (0,0) 采样，需平移才能对齐到 (x,y)；
        // 非正方形位图还需居中，图层裁剪方案统一处理这两种情况。

        D2D1_SIZE_F bmpSize = d2dCoverBitmap_->GetSize();
        float bmpW = bmpSize.width;
        float bmpH = bmpSize.height;

        // 将位图居中于封面正方形区域内
        float drawX = x + (size - bmpW) / 2.0f;
        float drawY = y + (size - bmpH) / 2.0f;
        D2D1_RECT_F destRect = D2D1::RectF(drawX, drawY, drawX + bmpW, drawY + bmpH);

        // 缓存裁剪几何和 Layer，仅在封面尺寸变化时重建
        // 避免每帧 CreateLayer 造成 D2D 内部资源耗尽（频谱引入后 card 模式每帧重绘）
        if (!coverClipGeo_ || std::abs(cachedCoverSize_ - size) > 0.5f) {
            coverClipGeo_.Reset();
            coverLayer_.Reset();
            d2dFactory_->CreateRoundedRectangleGeometry(rr, coverClipGeo_.GetAddressOf());
            D2D1_SIZE_F layerSize = D2D1::SizeF(size, size);
            renderTarget_->CreateLayer(&layerSize, coverLayer_.GetAddressOf());
            cachedCoverSize_ = size;
        }
        if (coverClipGeo_ && coverLayer_) {
            D2D1_LAYER_PARAMETERS layerParams = D2D1::LayerParameters(
                D2D1::InfiniteRect(), coverClipGeo_.Get(),
                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                D2D1::IdentityMatrix(),
                1.0f, nullptr,
                D2D1_LAYER_OPTIONS_NONE);
            renderTarget_->PushLayer(layerParams, coverLayer_.Get());
            renderTarget_->DrawBitmap(
                d2dCoverBitmap_.Get(), destRect, coverFadeAlpha_,
                D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, nullptr);
            renderTarget_->PopLayer();
        }
    } else {
        // 无封面：显示灰底圆角矩形 + 歌名首字 fallback
        // 同时重置主题色为默认灰蓝色，使卡片背景回归中性。
        coverThemeColor_ = D2D1::ColorF(0.45f, 0.45f, 0.50f, 1.0f);
        if (cardBackgroundBrush_) {
            cardBackgroundBrush_->SetColor(coverThemeColor_);
        }
        // 无封面时清除柔焦背景，回落纯色
        blurredCoverBg_.Reset();
        blurredBgBrush_.Reset();
        blurredBgBitmapW_ = 0.0f;
        // 无封面时重置 fade-in 状态
        coverFadingIn_ = false;
        coverFadeAlpha_ = 1.0f;
        // 兜底画刷按需创建并常驻（此前每帧 Create 两个画刷，纯音乐 / 封面下载期间持续堆分配）
        if (!coverFallbackBgBrush_) {
            renderTarget_->CreateSolidColorBrush(
                D2D1::ColorF(0.45f, 0.45f, 0.5f, 0.85f), coverFallbackBgBrush_.GetAddressOf());
        }
        if (coverFallbackBgBrush_) {
            renderTarget_->FillRoundedRectangle(rr, coverFallbackBgBrush_.Get());
        }

        // 绘制歌名首字符（fallbackChar），使用卡片字体 + next 颜色，高透明度弱化
        if (cardFallbackFormat_ && fallbackChar != L'\0') {
            if (!coverFallbackFgBrush_) {
                renderTarget_->CreateSolidColorBrush(
                    D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.60f), coverFallbackFgBrush_.GetAddressOf());
            }
            if (coverFallbackFgBrush_) {
                D2D1_RECT_F textRect = D2D1::RectF(x, y, x + size, y + size);
                renderTarget_->DrawTextW(&fallbackChar, 1, cardFallbackFormat_.Get(),
                                          textRect, coverFallbackFgBrush_.Get());
            }
        }
    }
}

/// 绘制单行卡片模式歌词（动画时使用，可独立控制透明度、偏移）
/// isCurrent = true  → 使用当前行字号/颜色（大字，亮色）
/// isCurrent = false → 使用下一行字号/颜色（小字，灰色）
void TaskbarRenderer::DrawCardLyricsSingle(const std::wstring& line,
                                           float x, float y, float availWidth,
                                           float yOffset, float alpha,
                                           bool isCurrent,
                                           ID2D1SolidColorBrush* brushOverride,
                                           float scrollOffset,
                                           IDWriteTextLayout* scrollLayout,
                                           double progress,
                                           bool karaokeEnabled) {
    if (!renderTarget_ || line.empty() || alpha <= 0.001f) return;

    const float h = static_cast<float>(height_);
    const float midY = h * 0.50f;
    const float dpiScale = static_cast<float>(dpi_) / 96.0f;
    // 应用用户设置的歌词偏移：首行用 cardLine1OffsetY，第二行用 cardLine2OffsetY
    const float userOffsetY = (isCurrent ? static_cast<float>(settings_.cardLine1OffsetY)
                                        : static_cast<float>(settings_.cardLine2OffsetY)) * dpiScale;

    IDWriteTextFormat* format = isCurrent ? cardCurrentFormat_.Get() : cardNextFormat_.Get();
    // 基础画刷：悬停歌曲信息用覆盖画刷；其余（当前行未唱部分 + 下一行）均为普通歌词颜色
    ID2D1SolidColorBrush* brush = brushOverride ? brushOverride : cardCurrentBrush_.Get();
    if (!format || !brush) return;

    D2D1_COLOR_F origColor = brush->GetColor();
    D2D1_COLOR_F animColor = origColor;
    animColor.a = std::max(0.0f, std::min(1.0f, origColor.a * alpha));
    brush->SetColor(animColor);

    D2D1_RECT_F layout = D2D1::RectF(x, y + yOffset + userOffsetY, x + availWidth, y + midY + yOffset + userOffsetY);
    if (scrollOffset > 0.0f && scrollLayout) {
        // 长歌词滚动：裁剪到行区域，按偏移左移绘制无换行布局
        // （scrollLayout 与本行文本对应，段落对齐=LEADING，文本起点=绘制原点）
        renderTarget_->PushAxisAlignedClip(layout, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        renderTarget_->DrawTextLayout(
            D2D1::Point2F(x - scrollOffset, layout.top), scrollLayout, brush);
        renderTarget_->PopAxisAlignedClip();
    } else {
        // 静态绘制：裁剪到行区域（下一行不滚动，超长文本截断显示开头，防止溢出盖到封面）
        renderTarget_->PushAxisAlignedClip(layout, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        renderTarget_->DrawTextW(
            line.c_str(), static_cast<UINT32>(line.size()),
            format, layout, brush);
        renderTarget_->PopAxisAlignedClip();
    }

    // ═════ 逐字高亮 + 跟唱流光（仅当前行；悬停歌曲信息/纯色覆盖时不叠加） ═════
    if (isCurrent && karaokeEnabled && progress > 0.0 && !brushOverride && cardHighlightBrush_) {
        // 文本宽度：滚动时取无换行布局 metrics（文本随滚动左移）；
        // 否则用缓存布局测量（左对齐 LEADING，文本从 layout.left 起）。
        float textWidth = 0.0f;
        float textLeft = layout.left;
        const bool scrolling = (scrollOffset > 0.0f && scrollLayout);
        if (scrolling) {
            DWRITE_TEXT_METRICS m{};
            if (SUCCEEDED(scrollLayout->GetMetrics(&m))) {
                textWidth = m.width;
                textLeft = x - scrollOffset;
            }
        } else {
            const float layoutHeight = layout.bottom - layout.top;
            if (cardKaraokeLayout_ && line == cardKaraokeText_ &&
                std::abs(cardKaraokeAvailWidth_ - availWidth) < 0.5f) {
                textWidth = cardKaraokeTextWidth_;
            } else {
                Microsoft::WRL::ComPtr<IDWriteTextLayout> newLayout;
                if (SUCCEEDED(dwriteFactory_->CreateTextLayout(
                        line.c_str(), static_cast<UINT32>(line.size()),
                        format, availWidth, layoutHeight,
                        newLayout.GetAddressOf())) && newLayout) {
                    DWRITE_TEXT_METRICS m{};
                    if (SUCCEEDED(newLayout->GetMetrics(&m))) {
                        cardKaraokeLayout_ = newLayout;
                        cardKaraokeText_ = line;
                        cardKaraokeAvailWidth_ = availWidth;
                        cardKaraokeTextWidth_ = m.width;
                        textWidth = m.width;
                    }
                }
            }
        }

        if (textWidth > 0.0f) {
            const float clamped = static_cast<float>(std::clamp(progress, 0.0, 1.0));
            const float highlightWidth = std::min(textWidth * clamped, textWidth);

            // 高亮歌词画刷透明度与基础画刷同步（行切换 fade 过渡自然带动填充淡入淡出）
            D2D1_COLOR_F hiOrig = cardHighlightBrush_->GetColor();
            D2D1_COLOR_F hi = hiOrig;
            hi.a = std::max(0.0f, std::min(1.0f, hiOrig.a * alpha));
            cardHighlightBrush_->SetColor(hi);

            // ── 逐字高亮：已唱部分裁剪重绘为高亮歌词色（硬切换，与单行模式一致） ──
            // 裁剪矩形与歌词可视区域 [layout.left, layout.right] 求交集：
            // 滚动时 textLeft 随偏移左移，不求交集会把已唱文字画到左侧封面上。
            if (highlightWidth > 0.0f) {
                const float clipL = std::max(textLeft, layout.left);
                const float clipR = std::min(textLeft + highlightWidth, layout.right);
                if (clipR > clipL) {
                    renderTarget_->PushAxisAlignedClip(
                        D2D1::RectF(clipL, layout.top, clipR, layout.bottom),
                        D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                    if (scrolling) {
                        renderTarget_->DrawTextLayout(
                            D2D1::Point2F(textLeft, layout.top), scrollLayout, cardHighlightBrush_.Get());
                    } else {
                        renderTarget_->DrawTextW(
                            line.c_str(), static_cast<UINT32>(line.size()),
                            format, layout, cardHighlightBrush_.Get());
                    }
                    renderTarget_->PopAxisAlignedClip();
                }
            }

            // ── 跟唱流光：亮-暗-亮对称窄带叠加在字形上（卡片高亮色渐变） ──
            // 整体裁剪到歌词可视区域，防止滚动后字形延伸到封面区域。
            if (SingGlowActive(karaokeEnabled, false, progress, true) && cardSingGlowBrush_) {
                const float front = textLeft + textWidth * clamped;
                if (SetupSingGlowBrush(front, false, settings_.cardFontSizeCurrent,
                                       cardSingGlowBrush_.Get())) {
                    cardSingGlowBrush_->SetOpacity(alpha);
                    renderTarget_->PushAxisAlignedClip(layout, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                    if (scrolling) {
                        renderTarget_->DrawTextLayout(
                            D2D1::Point2F(textLeft, layout.top), scrollLayout, cardSingGlowBrush_.Get());
                    } else {
                        renderTarget_->DrawTextW(
                            line.c_str(), static_cast<UINT32>(line.size()),
                            format, layout, cardSingGlowBrush_.Get());
                    }
                    renderTarget_->PopAxisAlignedClip();
                    cardSingGlowBrush_->SetOpacity(1.0f);
                }
            }

            cardHighlightBrush_->SetColor(hiOrig);
        }
    }

    brush->SetColor(origColor);
}

void TaskbarRenderer::DrawCardLyrics(const std::wstring& currentLine,
                                     const std::wstring& nextLine,
                                     float x, float y, float availWidth,
                                     float yOffset, float alpha,
                                     float /*curFontSizeScale*/, float /*nextFontSizeScale*/,
                                     ID2D1SolidColorBrush* brushOverride,
                                     const CardScrollInfo& curScroll,
                                     const CardScrollInfo& nextScroll,
                                     double progress) {
    if (!renderTarget_ || alpha <= 0.001f) return;

    const float dpiScale = static_cast<float>(dpi_) / 96.0f;
    const float vNudgeCur = 4.0f * dpiScale;   // 主歌词下移 4dp
    const float vNudgeNext = 2.0f * dpiScale;  // 副歌词上移 2dp
    const float halfH = static_cast<float>(height_) * 0.50f;

    if (!currentLine.empty()) {
        DrawCardLyricsSingle(currentLine, x, y + vNudgeCur, availWidth, yOffset, alpha,
                             /*isCurrent=*/true, brushOverride,
                             curScroll.offset, curScroll.layout,
                             progress, settings_.enableKaraoke);
    }

    if (!nextLine.empty()) {
        DrawCardLyricsSingle(nextLine, x, y + halfH - vNudgeNext, availWidth, yOffset, alpha,
                             /*isCurrent=*/false, brushOverride,
                             nextScroll.offset, nextScroll.layout);
    }
}

bool TaskbarRenderer::UpdateCardAnim(const std::string& currentLine,
                                     const std::string& nextLine,
                                     int currentLineIndex) {
    // 动画持续时间：350ms（快速过渡，减少新旧歌词重叠）
    constexpr double kDuration = 0.35;

    const bool lineChanged = (currentLineIndex >= 0 && cardLastLineIndex_ >= 0)
        ? (currentLineIndex != cardLastLineIndex_)
        : (currentLine != cardLastCurrentLine_);
    if (lineChanged && !currentLine.empty() && !cardLastCurrentLine_.empty()) {
        cardPrevCurrentLine_ = cardLastCurrentLine_;
        cardPrevNextLine_ = cardLastNextLine_;
        cardAnimState_ = CardAnimState::Animating;
        cardAnimProgress_ = 0.0f;

        LARGE_INTEGER li, freq;
        ::QueryPerformanceCounter(&li);
        ::QueryPerformanceFrequency(&freq);
        cardAnimStartTime_ = static_cast<double>(li.QuadPart) / static_cast<double>(freq.QuadPart);
    }

    cardLastCurrentLine_ = currentLine;
    cardLastNextLine_ = nextLine;
    cardLastLineIndex_ = currentLineIndex;

    if (cardAnimState_ == CardAnimState::Idle) {
        return false;
    }

    LARGE_INTEGER li, freq;
    ::QueryPerformanceCounter(&li);
    ::QueryPerformanceFrequency(&freq);
    double now = static_cast<double>(li.QuadPart) / static_cast<double>(freq.QuadPart);
    double elapsed = now - cardAnimStartTime_;
    cardAnimProgress_ = static_cast<float>(std::min(elapsed / kDuration, 1.0));

    if (cardAnimProgress_ >= 1.0f) {
        cardAnimState_ = CardAnimState::Idle;
        cardAnimProgress_ = 0.0f;
        return false;
    }

    return true;
}

// ═════ P3-①: 歌词行切换 fade 动画 ═════
// 检测歌词行变化 → 缓存旧行文本 → 启动 200ms EaseOut 交叉淡化。
// 返回 true 表示动画进行中，调用方据此触发持续重绘。
bool TaskbarRenderer::UpdateCoverFade()
{
    if (!coverFadingIn_) return false;

    const double now = static_cast<double>(GetTickCount64());
    const double elapsed = now - coverFadeStartTime_;
    const double dur = static_cast<double>(constants::COVER_FADE_DURATION_MS);

    if (elapsed >= dur) {
        // 动画完成
        coverFadeAlpha_ = 1.0f;
        coverFadingIn_ = false;
        return false;
    }

    // ease-out cubic
    const double t = elapsed / dur;
    const double eased = 1.0 - (1.0 - t) * (1.0 - t) * (1.0 - t);
    coverFadeAlpha_ = static_cast<float>(eased);
    return true;
}


} // namespace moekoe
