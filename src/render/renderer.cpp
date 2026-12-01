// SPDX-License-Identifier: Apache-2.0
// renderer.cpp - Direct2D + DirectWrite 渲染核心实现
// 窗口管理、D2D 资源生命周期、主循环
#include "render/renderer.h"
#include "render/renderer_utils.h"
#include "core/constants.h"
#include "util/logger.h"
#include "util/math_utils.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>
#include <thread>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace moekoe {
using renderer_utils::Utf8ToWide;
using renderer_utils::FirstUtf8CharAsWide;
using renderer_utils::GetCurrentTimeSeconds;

namespace {

// 频谱数据是否可绘制。只要采集线程已经发布了频段，就绘制最低高度的
// 胶囊条；静音时显示一排圆点比整块空白更能表明频谱通道已启用，
// 同时避免低音量/蓝牙设备的能量被固定阈值误过滤。
bool SpectrumHasSignal(const std::vector<float>& bands) {
    return !bands.empty();
}

} // namespace

CoverDownloadCtx::~CoverDownloadCtx() {
    CancelAndJoin();
}

void CoverDownloadCtx::CancelAndJoin() {
    cancelRequested.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lock(workerMutex);
    if (worker.joinable()) {
        // WinHTTP 下载在数据读取循环中检查 cancelRequested 退出；
        // 网络栈无响应时不能让渲染/退出线程无限等待。worker 的闭包持有
        // shared_ptr<CoverDownloadCtx>，因此超时 detach 后上下文仍安全存活。
        const DWORD waitResult = ::WaitForSingleObject(
            worker.native_handle(), constants::THREAD_JOIN_TIMEOUT_MS);
        if (waitResult == WAIT_OBJECT_0) {
            worker.join();
        } else {
            LogError("[COVER] Download worker did not stop within %d ms; detaching cleanup\n",
                     constants::THREAD_JOIN_TIMEOUT_MS);
            worker.detach();
        }
    }
    coverLoadInProgress.store(false, std::memory_order_release);
}

TaskbarRenderer::TaskbarRenderer() : coverCtx_(std::make_shared<CoverDownloadCtx>()) {}

TaskbarRenderer::~TaskbarRenderer() {
    Shutdown();
}

D2D1_COLOR_F TaskbarRenderer::ParseColor(const std::string& hex, float alpha) {
    if (hex.size() == 7 && hex[0] == '#') {
        unsigned int r = 0, g = 0, b = 0;
        if (sscanf_s(hex.c_str() + 1, "%02x%02x%02x", &r, &g, &b) == 3) {
            return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, alpha);
        }
    }
    return D2D1::ColorF(0.0f, 0.0f, 0.0f, alpha);
}

bool TaskbarRenderer::Initialize(HWND hwnd) {
    if (initialized_) return true;
    if (!hwnd) return false;
    hwnd_ = hwnd;

    dpi_ = ::GetDpiForWindow(hwnd);
    RECT rc{};
    ::GetWindowRect(hwnd, &rc);
    width_  = static_cast<UINT>(std::max<LONG>(rc.right - rc.left, 1));
    height_ = static_cast<UINT>(std::max<LONG>(rc.bottom - rc.top, 1));

    HRESULT hr = D2D1CreateFactory(
        D2D1_FACTORY_TYPE_SINGLE_THREADED,
        d2dFactory_.GetAddressOf());
    if (FAILED(hr)) return false;

    hr = ::CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        __uuidof(IWICImagingFactory),
        reinterpret_cast<void**>(wicFactory_.GetAddressOf()));
    if (FAILED(hr)) return false;

    hr = DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED,
        __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(dwriteFactory_.GetAddressOf()));
    if (FAILED(hr)) return false;

    // 嵌入模式的子窗口没有 WS_EX_LAYERED，不能 UpdateLayeredWindow。
    const LONG_PTR exStyle = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    useComposition_ = (exStyle & WS_EX_LAYERED) == 0;
    if (useComposition_) {
        composition_.reset(new CompositionSurface());
        if (!composition_->Initialize(d2dFactory_.Get(), hwnd_, width_, height_)) return false;
    }

    CreateRenderTarget();

    // 创建画刷（与 Resize / 设备丢失恢复共用同一套重建逻辑）
    RecreateBrushes();

    const std::wstring family = Utf8ToWide(settings_.fontFamily);
    // DPI 缩放因子：将 DIP 字号转换为物理像素，因为渲染目标使用默认 96 DPI
    const FLOAT dpiScale = static_cast<FLOAT>(dpi_) / 96.0f;
    if (dwriteFactory_ && !family.empty()) {
        dwriteFactory_->CreateTextFormat(
            family.c_str(), nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            static_cast<FLOAT>(settings_.fontSize) * dpiScale,
            L"zh-CN",
            textFormat_.GetAddressOf());
        if (textFormat_) {
            textFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            textFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            textFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        dwriteFactory_->CreateTextFormat(
            family.c_str(), nullptr,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            std::max<FLOAT>(8.0f, static_cast<FLOAT>(settings_.fontSize) - constants::TRANSLATION_FONT_SIZE_DELTA) * dpiScale,
            L"zh-CN",
            translationFormat_.GetAddressOf());
        if (translationFormat_) {
            translationFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            translationFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            translationFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        // 控制按钮图标文字格式（字体大小基于窗口高度）
        dwriteFactory_->CreateTextFormat(
            L"Segoe UI Symbol", nullptr,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            std::max<FLOAT>(8.0f, static_cast<FLOAT>(height_) * 0.49f),
            L"en-US",
            btnFormat_.GetAddressOf());
        if (btnFormat_) {
            btnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            btnFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
        // 卡片模式文本格式（两行不同字号）
        // 优先使用卡片专属字体 cardFontFamily，未设置时回落 fontFamily
        const std::wstring cardFamily = settings_.cardFontFamily.empty()
            ? family
            : Utf8ToWide(settings_.cardFontFamily);
        dwriteFactory_->CreateTextFormat(
            cardFamily.c_str(), nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            (std::max)(8.0f, static_cast<FLOAT>(settings_.cardFontSizeCurrent)) * dpiScale,
            L"zh-CN",
            cardCurrentFormat_.GetAddressOf());
        if (cardCurrentFormat_) {
            cardCurrentFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            cardCurrentFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            cardCurrentFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        dwriteFactory_->CreateTextFormat(
            cardFamily.c_str(), nullptr,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            (std::max)(8.0f, static_cast<FLOAT>(settings_.cardFontSizeNext)) * dpiScale,
            L"zh-CN",
            cardNextFormat_.GetAddressOf());
        if (cardNextFormat_) {
            cardNextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            cardNextFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            cardNextFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
        // 卡片模式 fallback 格式：无封面时绘制歌名首字符，字号与封面区域匹配
        dwriteFactory_->CreateTextFormat(
            cardFamily.c_str(), nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            (std::max)(10.0f, static_cast<FLOAT>(height_) * 0.35f),
            L"zh-CN",
            cardFallbackFormat_.GetAddressOf());
        if (cardFallbackFormat_) {
            cardFallbackFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            cardFallbackFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            cardFallbackFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }

        // 媒体卡片（点击弹出的歌曲卡片）文本格式：固定字号，按 DPI 缩放
        auto createMediaFormat = [&](Microsoft::WRL::ComPtr<IDWriteTextFormat>& out,
                                     DWRITE_FONT_WEIGHT weight, FLOAT sizeDip,
                                     DWRITE_TEXT_ALIGNMENT align) {
            dwriteFactory_->CreateTextFormat(
                cardFamily.c_str(), nullptr, weight,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                sizeDip * dpiScale, L"zh-CN", out.GetAddressOf());
            if (out) {
                out->SetTextAlignment(align);
                out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            }
        };
        createMediaFormat(mediaTitleFormat_,  DWRITE_FONT_WEIGHT_BOLD,   19.0f, DWRITE_TEXT_ALIGNMENT_LEADING);
        createMediaFormat(mediaArtistFormat_, DWRITE_FONT_WEIGHT_NORMAL, 13.0f, DWRITE_TEXT_ALIGNMENT_LEADING);
        createMediaFormat(mediaMetaFormat_,   DWRITE_FONT_WEIGHT_NORMAL, 11.0f, DWRITE_TEXT_ALIGNMENT_LEADING);
        createMediaFormat(mediaTimeFormat_,   DWRITE_FONT_WEIGHT_NORMAL, 11.0f, DWRITE_TEXT_ALIGNMENT_LEADING);
        dwriteFactory_->CreateTextFormat(
            L"Segoe UI Symbol", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            18.0f * dpiScale, L"en-US", mediaIconFormat_.GetAddressOf());
        if (mediaIconFormat_) {
            mediaIconFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            mediaIconFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            mediaIconFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        }
    }

    if (renderTarget_) {
        const D2D1_COLOR_F hi = ParseColor(settings_.highlightColor, 1.0f);
        const D2D1_COLOR_F no = ParseColor(settings_.normalColor, static_cast<float>(settings_.normalOpacity));
        renderTarget_->CreateSolidColorBrush(hi, highlightBrush_.GetAddressOf());
        renderTarget_->CreateSolidColorBrush(hi, stardustBrush_.GetAddressOf());
        renderTarget_->CreateSolidColorBrush(no, normalBrush_.GetAddressOf());
        renderTarget_->CreateSolidColorBrush(
            D2D1::ColorF(0.7f, 0.7f, 0.7f, 0.8f),
            translationBrush_.GetAddressOf());
        // 频谱画刷（用户自定义颜色，默认奶白色胶囊条 + 光晕）
        renderTarget_->CreateSolidColorBrush(
            ParseColor(settings_.spectrumColor, 1.0f),
            spectrumBrush_.GetAddressOf());
        // 卡片模式专用颜色画刷
        renderTarget_->CreateSolidColorBrush(
            ParseColor(settings_.cardCurrentColor, 1.0f),
            cardCurrentBrush_.GetAddressOf());
        renderTarget_->CreateSolidColorBrush(
            ParseColor(settings_.cardHighlightColor.empty()
                           ? settings_.highlightColor : settings_.cardHighlightColor, 1.0f),
            cardHighlightBrush_.GetAddressOf());
    }

    initialized_ = (renderTarget_ != nullptr);
    return initialized_;
}

void TaskbarRenderer::CreateRenderTarget() {
    if (!d2dFactory_ || !wicFactory_) return;

    wicBitmap_.Reset();
    renderTarget_.Reset();
    d2dCoverBitmap_.Reset();
    blurredCoverBg_.Reset();
    blurredBgBrush_.Reset();
    blurredBgBitmapW_ = 0.0f;
    cachedCoverUrl_.clear();
    // 位图随 renderTarget 一起失效：复位 fade 状态，避免残留的 fade 起点
    // 与新下载的封面叠加，导致暂停时封面停在半透明状态
    coverFadingIn_ = false;
    coverFadeAlpha_ = 1.0f;
    cachedLayout_.Reset();
    cachedKaraokeText_.clear();
    cachedTextWidth_ = 0.0f;
    // 依赖旧 renderTarget 的 Layer/Geometry 一并失效
    coverLayer_.Reset();
    coverClipGeo_.Reset();
    cachedCoverSize_ = -1.0f;

    if (useComposition_) {
        if (!composition_ || !composition_->Recreate(width_, height_)) return;
        renderTarget_ = composition_->RenderTarget();
    } else {
        wicBitmap_.Reset();
        HRESULT hr = wicFactory_->CreateBitmap(
            std::max<UINT>(1, width_), std::max<UINT>(1, height_),
            GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnDemand,
            wicBitmap_.GetAddressOf());
        if (FAILED(hr)) return;
        const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        hr = d2dFactory_->CreateWicBitmapRenderTarget(
            wicBitmap_.Get(), props,
            reinterpret_cast<ID2D1RenderTarget**>(renderTarget_.GetAddressOf()));
        if (FAILED(hr)) return;
    }
}

void TaskbarRenderer::RecreateBrushes() {
    // 重建所有与 renderTarget_ 绑定的实心画刷。
    // 三处调用：Initialize / Resize / D2DERR_RECREATE_TARGET 设备丢失恢复。
    // 画刷属于创建它的渲染目标，RT 重建后旧画刷全部失效；此前 Initialize
    // 与 Resize 各自维护一份重复代码，且重复路径用 GetAddressOf() 直接覆盖
    // 未先 Reset，每次调用泄漏 6~7 个 ID2D1SolidColorBrush
    if (!renderTarget_) return;
    highlightBrush_.Reset();
    normalBrush_.Reset();
    translationBrush_.Reset();
    spectrumBrush_.Reset();
    stardustBrush_.Reset();
    starGeometry_.Reset();
    cardCurrentBrush_.Reset();
    cardHighlightBrush_.Reset();
    cardSingGlowBrush_.Reset();
    cardBackgroundBrush_.Reset();
    mediaPanelBrush_.Reset();
    mediaBorderBrush_.Reset();
    mediaTextBrush_.Reset();
    mediaSubTextBrush_.Reset();
    mediaTrackBrush_.Reset();
    mediaAccentBrush_.Reset();
    mediaKnobBrush_.Reset();
    mediaIconBrush_.Reset();
    mediaHoverBrush_.Reset();
    const D2D1_COLOR_F hi = ParseColor(settings_.highlightColor, 1.0f);
    const D2D1_COLOR_F no = ParseColor(settings_.normalColor, static_cast<float>(settings_.normalOpacity));
    renderTarget_->CreateSolidColorBrush(hi, highlightBrush_.GetAddressOf());
    renderTarget_->CreateSolidColorBrush(hi, stardustBrush_.GetAddressOf());
    renderTarget_->CreateSolidColorBrush(no, normalBrush_.GetAddressOf());
    renderTarget_->CreateSolidColorBrush(
        D2D1::ColorF(0.7f, 0.7f, 0.7f, 0.8f),
        translationBrush_.GetAddressOf());
    renderTarget_->CreateSolidColorBrush(
        ParseColor(settings_.spectrumColor, 1.0f),
        spectrumBrush_.GetAddressOf());

    // 跟唱流光渐变画刷（参考 taskbar-lyrics-displayer 的 FollowLight）：
    // 对称亮-暗-亮夹层——亮核居中于卡拉OK前沿，两侧暗带压暗字形，
    // 制造"中间一道亮光、两边是影子"的对比；渐变轴 [0,1] 映射
    // [front - halfWidth, front + halfWidth]。
    // 单行模式取高亮色，卡片模式取卡片高亮歌词色。
    singGlowBrush_.Reset();
    CreateSingGlowGradient(hi, singGlowBrush_.GetAddressOf());
    cardSingGlowBrush_.Reset();
    {
        const std::string& cardHiHex = settings_.cardHighlightColor.empty()
            ? settings_.highlightColor : settings_.cardHighlightColor;
        CreateSingGlowGradient(ParseColor(cardHiHex, 1.0f),
                               cardSingGlowBrush_.GetAddressOf());
    }
    renderTarget_->CreateSolidColorBrush(
        ParseColor(settings_.cardCurrentColor, 1.0f),
        cardCurrentBrush_.GetAddressOf());
    renderTarget_->CreateSolidColorBrush(
        ParseColor(settings_.cardHighlightColor.empty()
                       ? settings_.highlightColor : settings_.cardHighlightColor, 1.0f),
        cardHighlightBrush_.GetAddressOf());
    // 封面位图已随旧 RT 失效（CreateRenderTarget 中重置），主题色回落默认灰蓝
    coverThemeColor_ = D2D1::ColorF(0.45f, 0.45f, 0.50f, 1.0f);
    renderTarget_->CreateSolidColorBrush(coverThemeColor_, cardBackgroundBrush_.GetAddressOf());

    // 媒体卡片画刷（参考 Win11 媒体浮窗的浅色主题；强调色沿用用户高亮色）
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.97f, 0.97f, 0.975f, 0.98f), mediaPanelBrush_.GetAddressOf());
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.06f), mediaBorderBrush_.GetAddressOf());
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.08f, 0.10f, 0.95f), mediaTextBrush_.GetAddressOf());
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.45f, 0.45f, 0.48f, 0.95f), mediaSubTextBrush_.GetAddressOf());
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.10f), mediaTrackBrush_.GetAddressOf());
    renderTarget_->CreateSolidColorBrush(ParseColor(settings_.highlightColor, 1.0f), mediaAccentBrush_.GetAddressOf());
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.15f, 0.15f, 0.17f, 1.0f), mediaKnobBrush_.GetAddressOf());
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.08f, 0.08f, 0.10f, 1.0f), mediaIconBrush_.GetAddressOf());
    renderTarget_->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.05f), mediaHoverBrush_.GetAddressOf());
}

void TaskbarRenderer::ReleasePresentResources() {
    if (presentMemDC_) {
        ::DeleteDC(presentMemDC_);
        presentMemDC_ = nullptr;
    }
    if (presentBitmap_) {
        ::DeleteObject(presentBitmap_);
        presentBitmap_ = nullptr;
    }
    presentBits_ = nullptr;
    presentWidth_ = presentHeight_ = 0;
}

bool TaskbarRenderer::EnsurePresentResources() {
    if (presentMemDC_ && presentBitmap_ && presentBits_ &&
        presentWidth_ == width_ && presentHeight_ == height_) {
        return true;
    }
    ReleasePresentResources();
    HDC screen = ::GetDC(nullptr);
    if (!screen) return false;
    presentMemDC_ = ::CreateCompatibleDC(screen);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(width_);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(height_);
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    presentBitmap_ = static_cast<HBITMAP>(::CreateDIBSection(
        screen, &bmi, DIB_RGB_COLORS, &presentBits_, nullptr, 0));
    ::ReleaseDC(nullptr, screen);
    if (!presentMemDC_ || !presentBitmap_ || !presentBits_) {
        ReleasePresentResources();
        return false;
    }
    ::SelectObject(presentMemDC_, presentBitmap_);
    presentWidth_ = width_;
    presentHeight_ = height_;
    return true;
}

void TaskbarRenderer::ApplySettings(const AppearanceConfig& s) {
    settings_ = s;
    cardTranslationMode_ = s.cardTranslationMode;
    if (initialized_) {
        textFormat_.Reset();
        translationFormat_.Reset();
        highlightBrush_.Reset();
        stardustBrush_.Reset();
        starGeometry_.Reset();
        normalBrush_.Reset();
        translationBrush_.Reset();
        HWND h = hwnd_;
        Shutdown();
        Initialize(h);
        // 强制下一帧重绘：设置变更后 lastState_ 已过期，
        // 若不重置则 Render() 可能因 stateChanged==false 跳过绘制，
        // 导致 layered window 仍显示旧帧（如封面关闭后仍可见）
        lastState_ = RenderState{};
    }
}

void TaskbarRenderer::Shutdown() {
    // 封面下载 worker 可能正在 WinHTTP 阻塞；先发取消并 join，
    // 确保 renderer 的共享上下文和 D2D 资源不会在后台线程之后失效。
    if (coverCtx_) coverCtx_->CancelAndJoin();
    ReleasePresentResources();
    cardHighlightBrush_.Reset();
    cardSingGlowBrush_.Reset();
    cardCurrentBrush_.Reset();
    cardBackgroundBrush_.Reset();
    mediaPanelBrush_.Reset();
    mediaBorderBrush_.Reset();
    mediaTextBrush_.Reset();
    mediaSubTextBrush_.Reset();
    mediaTrackBrush_.Reset();
    mediaAccentBrush_.Reset();
    mediaKnobBrush_.Reset();
    mediaIconBrush_.Reset();
    mediaHoverBrush_.Reset();
    d2dCoverBitmap_.Reset();
    blurredCoverBg_.Reset();
    blurredBgBrush_.Reset();
    blurredBgBitmapW_ = 0.0f;
    cachedCoverUrl_.clear();       // 清除 URL 缓存，避免重建后误判无需下载
    coverCtx_->coverLoadInProgress.store(false, std::memory_order_release);
    // 不复位取消标志或代际编号：若 WinHTTP 在超时后仍滞留，旧 worker 必须
    // 永远保持可取消且其结果不能与重建后的新下载使用相同代际。
    coverCtx_->coverDownloadGen.fetch_add(1, std::memory_order_acq_rel);
    {
        // 排空无锁队列中可能残留的封面数据
        std::vector<uint8_t> stale;
        while (coverCtx_->pendingCoverQueue.try_dequeue(stale)) { }
    }
    coverLayer_.Reset();
    coverClipGeo_.Reset();
    cachedCoverSize_ = -1.0f;
    cardNextFormat_.Reset();
    cardCurrentFormat_.Reset();
    cardFallbackFormat_.Reset();
    mediaTitleFormat_.Reset();
    mediaArtistFormat_.Reset();
    mediaMetaFormat_.Reset();
    mediaTimeFormat_.Reset();
    mediaIconFormat_.Reset();
    translationBrush_.Reset();
    highlightBrush_.Reset();
    stardustBrush_.Reset();
    starGeometry_.Reset();
    normalBrush_.Reset();
    spectrumBrush_.Reset();
    translationFormat_.Reset();
    textFormat_.Reset();
    btnFormat_.Reset();   // 控制按钮文字格式同样要释放，否则每次设置应用周期泄漏一个 IDWriteTextFormat
    renderTarget_.Reset();
    composition_.reset();
    wicBitmap_.Reset();
    dwriteFactory_.Reset();
    wicFactory_.Reset();
    d2dFactory_.Reset();
    initialized_ = false;
    hwnd_ = nullptr;
}

void TaskbarRenderer::Resize(UINT width, UINT height, UINT dpi) {
    width_  = width;
    height_ = height;
    dpi_    = dpi;
    if (!useComposition_) ReleasePresentResources();
    CreateRenderTarget();
    RecreateBrushes();
    // 重建按钮文字格式（高度可能变化）
    btnFormat_.Reset();
    if (dwriteFactory_) {
        dwriteFactory_->CreateTextFormat(
            L"Segoe UI Symbol", nullptr,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            std::max<FLOAT>(8.0f, static_cast<FLOAT>(height_) * 0.49f),
            L"en-US",
            btnFormat_.GetAddressOf());
        if (btnFormat_) {
            btnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            btnFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
}

void TaskbarRenderer::PresentFrame() {
    if (!hwnd_ || !::IsWindowVisible(hwnd_)) return;
    if (useComposition_) {
        if (!composition_ || !composition_->Present()) CreateRenderTarget();
    } else {
        PresentToLayeredWindow();
    }
}

void TaskbarRenderer::PresentToLayeredWindow() {
    if (!wicBitmap_ || !hwnd_) return;

    // 检查窗口是否可见
    if (!::IsWindowVisible(hwnd_)) {
        return;
    }

    WICRect rcLock = { 0, 0, static_cast<INT>(width_), static_cast<INT>(height_) };
    Microsoft::WRL::ComPtr<IWICBitmapLock> lock;
    HRESULT hr = wicBitmap_->Lock(&rcLock, WICBitmapLockRead, lock.GetAddressOf());
    if (FAILED(hr)) {
        Log("[PRESENT] Lock failed: 0x%08X\n", hr);
        return;
    }

    UINT cbStride = 0, cbSize = 0;
    BYTE* pData = nullptr;
    hr = lock->GetStride(&cbStride);
    if (FAILED(hr)) return;
    hr = lock->GetDataPointer(&cbSize, &pData);
    if (FAILED(hr) || !pData) return;

    if (!EnsurePresentResources()) return;
    const UINT dstStride = width_ * 4;
    const UINT srcStride = cbStride;
    const UINT rowBytes = (std::min)(dstStride, srcStride);
    auto* dst = static_cast<BYTE*>(presentBits_);
    if (dstStride == srcStride && rowBytes == dstStride) {
        // stride 一致时一次性拷贝，省去逐行 memcpy 的循环开销
        memcpy(dst, pData, static_cast<size_t>(rowBytes) * height_);
    } else {
        for (UINT y = 0; y < height_; ++y) {
            memcpy(dst + static_cast<size_t>(y) * dstStride,
                   pData + static_cast<size_t>(y) * srcStride, rowBytes);
        }
    }

    HDC hdcScreen = ::GetDC(nullptr);
    if (!hdcScreen) return;
    if (presentMemDC_ && presentBitmap_) {

        POINT ptSrc = { 0, 0 };
        SIZE sz = { static_cast<LONG>(width_), static_cast<LONG>(height_) };
        POINT ptDst;
        RECT winRect{};
        ::GetWindowRect(hwnd_, &winRect);
        ptDst.x = winRect.left;
        ptDst.y = winRect.top;

        BLENDFUNCTION bf = {};
        bf.BlendOp             = AC_SRC_OVER;
        bf.SourceConstantAlpha = 255;
        bf.AlphaFormat         = AC_SRC_ALPHA;

        BOOL result = ::UpdateLayeredWindow(
            hwnd_, hdcScreen, &ptDst, &sz,
            presentMemDC_, &ptSrc, 0, &bf, ULW_ALPHA);
        if (!result) {
            Log("[PRESENT] UpdateLayeredWindow failed: %lu\n", ::GetLastError());
        }
    }
    ::ReleaseDC(nullptr, hdcScreen);
}

void TaskbarRenderer::Render(const RenderState& stateIn) {
    if (!initialized_ || !renderTarget_) return;

    // 左右侧任务栏的可用宽度不足以可靠呈现双行卡片；运行时强制走单行路径。
    // 不改写 settings_，这样返回顶部/底部任务栏时会自动恢复用户保存的卡片模式。
    const bool cardMode = settings_.displayMode == "card" && !isVerticalTaskbar_;

    // 悬停时用歌曲信息替换歌词显示，移开后自动恢复：
    //   双行（卡片）模式：第一行歌曲名，第二行歌手
    //   单行（卡拉OK）模式：仅歌曲名
    RenderState hoveredState = stateIn;
    if (hoveredState.isHovering) {
        const std::string songName = !hoveredState.songName.empty()
            ? hoveredState.songName : hoveredState.songTitle;
        if (!songName.empty()) {
            hoveredState.currentLine = songName;
            hoveredState.currentTranslated.clear();
            hoveredState.nextLine = cardMode ? hoveredState.artist : std::string();
            hoveredState.nextTranslated.clear();
            hoveredState.hasLyrics = true;
            hoveredState.progress  = 0.0;  // 歌曲信息不做逐字高亮
            hoveredState.showSongInfo = true;
        }
    }
    const RenderState& state = hoveredState;

    // 跑马灯状态机更新（仅 karaoke 模式）
    bool marqueeNeedsRedraw = false;
    float scrollOffset = 0.0f;
    if (!cardMode) {
        const float dpiScale = static_cast<float>(dpi_) / 96.0f;
        float padLeft = isVerticalTaskbar_
            ? constants::TEXT_PADDING_X * 0.4f * dpiScale
            : constants::TEXT_PADDING_X * dpiScale;
        const float padRight = padLeft; // baseRightPadding（封面调整前）
        const bool showLyrics = (state.hasLyrics && !state.currentLine.empty());
        if (isVerticalTaskbar_) {
            // 上下排布时按可用高度计算滚动距离，主歌词有翻译时只使用上半区。
            float contentTop = padLeft;
            if (settings_.enableCover && showLyrics) {
                const float coverSize = std::max(0.0f, std::min({
                    static_cast<float>(settings_.coverSize) * dpiScale * 0.8f,
                    static_cast<float>(width_) - padLeft * 2.0f,
                    static_cast<float>(height_) * 0.38f}));
                contentTop += coverSize + padLeft * 0.5f;
            }
            float availableHeight = std::max(1.0f,
                static_cast<float>(height_) - contentTop - padRight);
            if (settings_.enableTranslation && settings_.translationMode == "below" &&
                !state.currentTranslated.empty()) {
                availableHeight *= 0.52f;
            }
            const bool useTranslation = settings_.translationMode == "replace" &&
                settings_.enableTranslation && !state.currentTranslated.empty();
            const std::wstring marqueeText = Utf8ToWide(
                useTranslation ? state.currentTranslated : state.currentLine);
            const float glyphHeight = std::max(8.0f,
                static_cast<float>(settings_.fontSize) * dpiScale * 1.15f);
            scrollOffset = UpdateVerticalMarquee(marqueeText, static_cast<float>(state.progress), glyphHeight,
                                                 availableHeight, marqueeNeedsRedraw);
        } else if (settings_.enableCover && showLyrics) {
            // 横向任务栏中封面占据歌词的左侧空间。
            const float coverSize = static_cast<float>(settings_.coverSize) * dpiScale;
            const float gap = static_cast<float>(settings_.cardGap) * dpiScale;
            padLeft += coverSize + gap;
        }
        if (!isVerticalTaskbar_) {
            const float availWidth = static_cast<float>(width_) - padLeft - padRight;
            scrollOffset = UpdateMarquee(state.currentLine, static_cast<float>(state.progress), marqueeNeedsRedraw, availWidth);
        }
    }

    // 卡片模式歌词切换动画更新
    bool cardScrollNeedsRedraw = false;
    if (cardMode) {
        cardScrollNeedsRedraw = UpdateCardAnim(state.currentLine, state.nextLine,
                                               state.currentLineIndex);
    }

    // 卡片模式跑马灯（长歌词滚动，仅当前行生效）
    // 仅在 displayMode=="card" 且关闭"歌词显示扩展"且跑马灯开启时启用；
    // 进度驱动单程滚动：偏移跟随逐字高亮进度（边滚动边高亮），滚到尽头停住。
    bool cardMarqueeNeedsRedraw = false;
    CardScrollInfo cardCurScroll, cardNextScroll;
    if (cardMode) {
        const bool marqueeEnabled = !settings_.cardDynamicWidth && settings_.enableMarquee;
        const float dpiScale = static_cast<float>(dpi_) / 96.0f;
        const float paddingX = constants::TEXT_PADDING_X * dpiScale;
        const float coverPart = settings_.enableCover
            ? (static_cast<float>(settings_.coverSize) + static_cast<float>(settings_.cardGap)) * dpiScale
            : 0.0f;
        const float cardAvailWidth = std::max(0.0f,
            static_cast<float>(width_) - paddingX * 2.0f - coverPart);
        const float cardBoxHeight = static_cast<float>(height_) * 0.5f;

        // 与卡片渲染路径的翻译替换逻辑保持一致（见下方 cardState 处理）
        std::string dispCur = state.currentLine;
        if (settings_.enableTranslation) {
            if (cardTranslationMode_ == "replace" && !state.currentTranslated.empty()) {
                dispCur = state.currentTranslated;
            }
            // "dual" 模式下一行显示译文，当前行仍为原文，无需处理
        }

        cardCurScroll.offset = UpdateCardMarquee(
            cardMarqueeCur_, Utf8ToWide(dispCur), cardCurrentFormat_.Get(),
            cardAvailWidth, cardBoxHeight, marqueeEnabled, state.progress,
            cardMarqueeNeedsRedraw);
        cardCurScroll.layout = cardMarqueeCur_.layout.Get();
        // 下一行不滚动（cardNextScroll 保持默认零偏移，静止显示开头）
    }

    // P3: 歌词切换动画 + 进度弹簧（仅 karaoke 模式）
    bool kP3NeedsRedraw = false;
    // 先获取当前时间供后续弹簧步进重用（避免多次 QPC 调用）
    const double now = GetCurrentTimeSeconds();
    double smoothProgress = state.progress; // 默认值：弹簧未启动时直接用原始进度
    if (!cardMode && state.hasLyrics && !state.currentLine.empty()) {
        // 翻译替换模式下，歌词切换动画应使用替换后的文本
        const bool isReplaceEarly = (settings_.translationMode == "replace" &&
                                     settings_.enableTranslation &&
                                     !state.currentTranslated.empty());
        const std::wstring fadeLineW = isReplaceEarly
            ? Utf8ToWide(state.currentTranslated)
            : Utf8ToWide(state.currentLine);
        if (UpdateLyricFade(fadeLineW)) {
            kP3NeedsRedraw = true;
        }
        if (UpdateProgressSpring(state.progress, now)) {
            kP3NeedsRedraw = true;
        }
        smoothProgress = springProgress_;
    }

    bool stateChanged = (state.hasLyrics != lastState_.hasLyrics ||
                         state.currentLine != lastState_.currentLine ||
                         state.currentTranslated != lastState_.currentTranslated ||
                         state.isPlaying != lastState_.isPlaying ||
                         state.isHovering != lastState_.isHovering ||
                         state.isDragging != lastState_.isDragging ||
                         state.nextLine != lastState_.nextLine ||
                         state.coverArtUrl != lastState_.coverArtUrl ||
                         state.songName != lastState_.songName ||
                         state.songTitle != lastState_.songTitle ||
                         state.artist != lastState_.artist ||
                         state.spectrumBands != lastState_.spectrumBands ||
                         std::abs(state.progress - lastState_.progress) > 0.001);
    // 跑马灯滚动动画期间也需要重绘
    // 异步封面下载完成后，队列可能在两次状态消息之间才收到数据；
    // 即使歌词/频谱状态没有变化，也必须主动进入渲染流程消费队列，
    // 否则只能等鼠标悬停触发 WM_RENDER_UPDATE 才显示真实封面。
    const bool coverQueuePending = coverCtx_ &&
        (coverCtx_->coverLoadInProgress.load(std::memory_order_acquire) ||
         coverCtx_->pendingCoverQueue.size_approx() > 0);
    // 无封面位图时持续重绘，确保下载结果和 fallback 都能及时落屏。
    // coverFadingIn_ 也必须计入：封下载完成后会启动 350ms fade-in（alpha 从 0 开始），
    // 暂停状态下 progress 冻结、stateChanged 为 false，若不持续重绘推进 fade，
    // 画面会停在 alpha≈0 的“封面消失”状态，只能等 hover 触发重绘才恢复。
    const bool needCoverRedraw = settings_.enableCover &&
        ((state.isPlaying && !state.coverArtUrl.empty() && !d2dCoverBitmap_) ||
         coverQueuePending || coverFadingIn_);
    if (!stateChanged && !marqueeNeedsRedraw && !needCoverRedraw &&
        !cardScrollNeedsRedraw && !cardMarqueeNeedsRedraw && !kP3NeedsRedraw) {
        return;
    }

    // P3-①: 歌词行切换 fade 启动后的首帧 —— 缓存旧行翻译（此时 lastState_ 尚未更新，仍保留上一帧的值）
    if (lyricFadeActive_ && lyricFadeOldTrans_.empty()) {
        lyricFadeOldTrans_ = Utf8ToWide(lastState_.currentTranslated);
    }

    lastState_ = state;

    RECT rc{};
    ::GetWindowRect(hwnd_, &rc);
    const UINT w = static_cast<UINT>(std::max<LONG>(rc.right - rc.left, 1));
    const UINT h = static_cast<UINT>(std::max<LONG>(rc.bottom - rc.top, 1));
    if (w != width_ || h != height_) {
        Resize(w, h, dpi_);
    }

    renderTarget_->BeginDraw();

    // 悬停时填充极低 alpha 背景，使整个窗口区域可接收鼠标消息
    // alpha ≈ 1/255 肉眼不可见，但 Windows 不会将鼠标消息穿透
    if (state.isDragging) {
        // 拖动时显示可见边框，让用户看清窗口范围
        renderTarget_->Clear(D2D1::ColorF(0, 0, 0, 0.15f));
    } else if (state.isHovering) {
        renderTarget_->Clear(D2D1::ColorF(0, 0, 0, 0.004f));
    } else {
        renderTarget_->Clear(D2D1::ColorF(0, 0, 0, 0.0f));
    }

    if (cardMode) {
        // ═════ 卡片样式渲染路径 ═════
        if (state.hasLyrics && !state.currentLine.empty()) {
            // 卡片模式翻译处理
            RenderState cardState = state;
            if (settings_.enableTranslation) {
                if (cardTranslationMode_ == "replace") {
                    // 仅翻译：第1行=译文当前行，第2行=译文下一行
                    if (!state.currentTranslated.empty()) {
                        cardState.currentLine = state.currentTranslated;
                        cardState.nextLine = state.nextTranslated;
                    }
                } else if (cardTranslationMode_ == "dual") {
                    // 原文+翻译：第1行=原文当前行，第2行=译文当前行
                    // 若当前行无翻译，回退为原文下一行
                    if (!state.currentTranslated.empty()) {
                        cardState.nextLine = state.currentTranslated;
                    }
                    // 无翻译时 cardState.nextLine 保持原值（原文下一行），无需额外处理
                }
                // "off"（仅原文）：不修改，cardState 保持原始双行
            }
            if (isVerticalTaskbar_) {
                RenderCardStyleVertical(cardState);
            } else {
                RenderCardStyle(cardState, cardCurScroll, cardNextScroll);
            }
        } else if (state.isPlaying) {
            // 纯音乐：封面 + 频谱/文字
            const float dpiScale = static_cast<float>(dpi_) / 96.0f;
            const float gap = static_cast<float>(settings_.cardGap) * dpiScale;
            const float paddingX = constants::TEXT_PADDING_X * dpiScale;
            const bool showCover = settings_.enableCover;
            const bool showText = (settings_.spectrumMode == "text");
            // 与有歌词时保持一致：纯音乐也绘制卡片毛玻璃背景
            DrawCardBackground();
            float contentX = paddingX;
            float contentY = 0.0f;
            float contentW = static_cast<float>(width_) - paddingX * 2.0f;
            float contentH = static_cast<float>(height_);
            if (showCover && isVerticalTaskbar_) {
                // 左右侧任务栏很窄：封面置顶、频谱/提示文字置于下方，
                // 禁止沿用横向“封面左、内容右”的布局而把内容排到任务栏外。
                const float narrowPadding = paddingX * 0.5f;
                const float coverSize = std::max(0.0f, std::min({
                    static_cast<float>(settings_.coverSize) * dpiScale * 0.8f,
                    static_cast<float>(width_) - narrowPadding * 2.0f,
                    static_cast<float>(height_) * 0.38f}));
                const float coverOffsetPx = static_cast<float>(settings_.coverOffsetX) * dpiScale;
                const float coverX = std::clamp((static_cast<float>(width_) - coverSize) * 0.5f + coverOffsetPx,
                                                narrowPadding,
                                                std::max(narrowPadding, static_cast<float>(width_) - narrowPadding - coverSize));
                wchar_t fallback = FirstUtf8CharAsWide(state.songName);
                DrawCoverArt(state.coverArtUrl, fallback, coverX, narrowPadding, coverSize);
                contentX = narrowPadding;
                contentY = narrowPadding + coverSize + narrowPadding * 0.5f;
                contentW = static_cast<float>(width_) - narrowPadding * 2.0f;
                contentH = std::max(0.0f, static_cast<float>(height_) - contentY - narrowPadding);
            } else if (showCover) {
                const float coverSize = static_cast<float>(settings_.coverSize) * dpiScale;
                wchar_t fallback = FirstUtf8CharAsWide(state.songName);
                const float coverOffsetPx = static_cast<float>(settings_.coverOffsetX) * dpiScale;
                DrawCoverArt(state.coverArtUrl, fallback, paddingX + coverOffsetPx,
                             (static_cast<float>(height_) - coverSize) / 2.0f, coverSize);
                contentX = paddingX + coverSize + gap;
                contentW = static_cast<float>(width_) - contentX - paddingX;
            }
            if (showText) {
                // 显示"纯音乐，请欣赏"文字
                static const std::wstring kInstrumentalText = L"纯音乐，请欣赏";
                if (cardCurrentFormat_ && cardCurrentBrush_ && contentW > 10.0f) {
                    D2D1_RECT_F layout = D2D1::RectF(contentX, contentY,
                        contentX + contentW, contentY + contentH);
                    renderTarget_->DrawTextW(
                        kInstrumentalText.c_str(),
                        static_cast<UINT32>(kInstrumentalText.size()),
                        cardCurrentFormat_.Get(), layout, cardCurrentBrush_.Get());
                }
            } else if (SpectrumHasSignal(state.spectrumBands) && contentW > 10.0f && contentH > 4.0f) {
                const float specH = constants::SPECTRUM_CARD_HEIGHT_DP * dpiScale;
                const float specY = contentY + (contentH - specH) * 0.5f;
                DrawSpectrumBars(state.spectrumBands, contentX, contentW, specY,
                                 std::min(specH, contentH), settings_.spectrumOpacity);
            }
        }
    } else {
        // ═════ 卡拉OK渲染路径 ═════
        // 垂直任务栏时减小内边距以适应窄窗口
        const float layoutDpiScale = static_cast<float>(dpi_) / 96.0f;
        float vertPaddingX = isVerticalTaskbar_
            ? constants::TEXT_PADDING_X * 0.4f * layoutDpiScale
            : constants::TEXT_PADDING_X * layoutDpiScale;

        // 单行背景：毛玻璃效果（与双行背景逻辑一致）
        // 仅当显式设置为 frosted 模式时绘制，transparent 时跳过；
        // 仅在存在显示内容（歌词，或纯音乐播放中）时绘制，
        // 暂停纯音乐后整窗清空，避免残留毛玻璃背景。
        const bool showLyrics = (state.hasLyrics && !state.currentLine.empty());
        if ((showLyrics || state.isPlaying) &&
            settings_.singleLineBackgroundMode != "transparent" && cardBackgroundBrush_) {
            const float dpiScale = static_cast<float>(dpi_) / 96.0f;
            D2D1_RECT_F bgRect = D2D1::RectF(0.0f, 0.0f,
                static_cast<float>(width_), static_cast<float>(height_));
            D2D1_ROUNDED_RECT bgRR = D2D1::RoundedRect(bgRect,
                constants::CARD_COVER_RADIUS_DP * dpiScale,
                constants::CARD_COVER_RADIUS_DP * dpiScale);
            cardBackgroundBrush_->SetOpacity(constants::COVER_THEME_ALPHA);
            renderTarget_->FillRoundedRectangle(bgRR, cardBackgroundBrush_.Get());
            cardBackgroundBrush_->SetOpacity(1.0f);
        }

        // 保存封面调整前的基础右 padding（歌词右边缘不随封面偏移）
        const float baseRightPadding = vertPaddingX;

        // 封面参数（单行歌词模式）：先调整 padding 让歌词在正确位置渲染，
        // 封面在歌词绘制后绘制，自然覆盖延伸到封面区域的歌词文字
        float coverLeft = 0.0f, coverTop = 0.0f, coverSize = 0.0f;
        wchar_t coverFallback = L' ';
        bool hasCover = false;
        D2D1_RECT_F verticalLyricLayout{};
        D2D1_RECT_F verticalTranslationLayout{};
        const D2D1_RECT_F* lyricLayoutOverride = nullptr;
        const D2D1_RECT_F* translationLayoutOverride = nullptr;

        if (settings_.enableCover && showLyrics) {
            const float dpiScale = static_cast<float>(dpi_) / 96.0f;
            const float gap = static_cast<float>(settings_.cardGap) * dpiScale;
            const float coverOffsetPx = static_cast<float>(settings_.coverOffsetX) * dpiScale;
            coverFallback = FirstUtf8CharAsWide(state.songName);
            if (isVerticalTaskbar_) {
                // 左右侧任务栏采用上下布局：封面在顶部，歌词使用下方完整宽度。
                // 同时限制封面尺寸和偏移，绝不让它越过窄任务栏的边界。
                coverSize = std::max(0.0f, std::min({
                    static_cast<float>(settings_.coverSize) * dpiScale * 0.8f,
                    static_cast<float>(width_) - baseRightPadding * 2.0f,
                    static_cast<float>(height_) * 0.38f}));
                coverTop = baseRightPadding;
                coverLeft = std::clamp((static_cast<float>(width_) - coverSize) * 0.5f + coverOffsetPx,
                                       baseRightPadding,
                                       std::max(baseRightPadding,
                                                static_cast<float>(width_) - baseRightPadding - coverSize));
            } else {
                coverSize = static_cast<float>(settings_.coverSize) * dpiScale;
                // 封面垂直居中（coverSize 大于窗口高度时居顶）
                coverTop = std::max(0.0f, (static_cast<float>(height_) - coverSize) / 2.0f);
                coverLeft = vertPaddingX + coverOffsetPx;
                // 横向任务栏中歌词向右偏移，让出封面空间。
                vertPaddingX += coverSize + gap;
            }
            hasCover = true;
        }

        if (isVerticalTaskbar_) {
            const float top = hasCover
                ? coverTop + coverSize + baseRightPadding * 0.5f : baseRightPadding;
            const float bottom = std::max(top, static_cast<float>(height_) - baseRightPadding);
            const bool showTranslation = settings_.enableTranslation &&
                settings_.translationMode == "below" && !state.currentTranslated.empty();
            if (showTranslation) {
                const float mid = top + (bottom - top) * 0.52f;
                verticalLyricLayout = D2D1::RectF(baseRightPadding, top,
                                                   static_cast<float>(width_) - baseRightPadding, mid);
                verticalTranslationLayout = D2D1::RectF(baseRightPadding, mid,
                                                         static_cast<float>(width_) - baseRightPadding, bottom);
                translationLayoutOverride = &verticalTranslationLayout;
            } else {
                verticalLyricLayout = D2D1::RectF(baseRightPadding, top,
                                                   static_cast<float>(width_) - baseRightPadding, bottom);
            }
            lyricLayoutOverride = &verticalLyricLayout;
        }

        if (state.hasLyrics && !state.currentLine.empty()) {
            const std::wstring lineW = Utf8ToWide(state.currentLine);
            const float* padPtr = &vertPaddingX;
            const float* padRightPtr = &baseRightPadding;

            // 翻译替换模式：用翻译文本替换原文显示
            const bool isReplaceMode = (settings_.translationMode == "replace" &&
                                        settings_.enableTranslation &&
                                        !state.currentTranslated.empty());
            const std::wstring displayLine = isReplaceMode
                ? Utf8ToWide(state.currentTranslated) : lineW;
            // 星尘跟唱与翻译显示互斥（参考实现语义：显示翻译时关闭星尘）
            const bool stardustAllowed = settings_.enableStardust &&
                                         !isReplaceMode &&
                                         !(settings_.enableTranslation &&
                                           !state.currentTranslated.empty());
            const double songPositionMs = state.currentTime * 1000.0;

            // P3-①: 歌词行切换 fade 过渡 —— 旧行淡出 + 新行淡入，EaseOut 交叉
            if (lyricFadeActive_) {
                const double elapsed = now - lyricFadeStartTime_;
                const double dur = static_cast<double>(constants::LYRIC_FADE_DURATION_MS) / 1000.0;
                double rawT = elapsed / dur;
                if (rawT >= 1.0) rawT = 1.0;
                const float fadeT = math::EaseOutCubic(static_cast<float>(rawT));

                // 旧行：progress=1.0（已完成），无卡拉OK、无跑马灯，渐隐
                DrawHighlightedTextPerCharacter(lyricFadeOldText_, 1.0, false, 0.0f,
                                               padPtr, 1.0f - fadeT, padRightPtr, lyricLayoutOverride);
                // 旧行翻译（同步渐隐）
                if (settings_.enableTranslation && settings_.translationMode == "below" && !lyricFadeOldTrans_.empty()) {
                    DrawTranslatedText(lyricFadeOldTrans_, padPtr, 1.0f - fadeT,
                                       padRightPtr, translationLayoutOverride);
                }

                // 新行：弹簧平滑进度 + 卡拉OK + 跑马灯，渐显
                DrawHighlightedTextPerCharacter(displayLine, smoothProgress, settings_.enableKaraoke,
                                               scrollOffset, padPtr, fadeT, padRightPtr, lyricLayoutOverride,
                                               state.showSongInfo,
                                               state.charProgress, songPositionMs,
                                               state.isPlaying, stardustAllowed);
                if (settings_.enableTranslation && settings_.translationMode == "below" && !state.currentTranslated.empty()) {
                    const std::wstring trW = Utf8ToWide(state.currentTranslated);
                    DrawTranslatedText(trW, padPtr, fadeT, padRightPtr, translationLayoutOverride);
                }
            } else {
                // 非 fade：正常渲染（使用弹簧平滑进度）
                DrawHighlightedTextPerCharacter(displayLine, smoothProgress, settings_.enableKaraoke,
                                               scrollOffset, padPtr, 1.0f, padRightPtr, lyricLayoutOverride,
                                               state.showSongInfo,
                                               state.charProgress, songPositionMs,
                                               state.isPlaying, stardustAllowed);

                if (settings_.enableTranslation && settings_.translationMode == "below" && !state.currentTranslated.empty()) {
                    const std::wstring trW = Utf8ToWide(state.currentTranslated);
                    DrawTranslatedText(trW, padPtr, 1.0f, padRightPtr, translationLayoutOverride);
                }
            }
            // 歌词绘制完成后，在歌词上方绘制封面（覆盖延伸到封面区域的歌词文字）
            if (hasCover) {
                DrawCoverArt(state.coverArtUrl, coverFallback, coverLeft, coverTop, coverSize);
            }
        } else {
            if (state.isPlaying) {
                // 单行歌词模式下无歌词时：封面（可选）+ 频谱/文字
                const float dpiScale = static_cast<float>(dpi_) / 96.0f;
                const bool showText = (settings_.spectrumMode == "text");
                float contentX = vertPaddingX;
                float contentY = 0.0f;
                if (settings_.enableCover) {
                    const float gap = static_cast<float>(settings_.cardGap) * dpiScale;
                    const float coverOffsetPx = static_cast<float>(settings_.coverOffsetX) * dpiScale;
                    wchar_t fallback = FirstUtf8CharAsWide(state.songName);
                    if (isVerticalTaskbar_) {
                        const float narrowPadding = baseRightPadding;
                        const float pmCoverSize = std::max(0.0f, std::min({
                            static_cast<float>(settings_.coverSize) * dpiScale * 0.8f,
                            static_cast<float>(width_) - narrowPadding * 2.0f,
                            static_cast<float>(height_) * 0.38f}));
                        const float coverX = std::clamp(
                            (static_cast<float>(width_) - pmCoverSize) * 0.5f + coverOffsetPx,
                            narrowPadding,
                            std::max(narrowPadding,
                                     static_cast<float>(width_) - narrowPadding - pmCoverSize));
                        DrawCoverArt(state.coverArtUrl, fallback, coverX, narrowPadding, pmCoverSize);
                        contentX = narrowPadding;
                        contentY = narrowPadding + pmCoverSize + narrowPadding * 0.5f;
                    } else {
                        const float pmCoverSize = static_cast<float>(settings_.coverSize) * dpiScale;
                        const float coverY = std::max(0.0f, (static_cast<float>(height_) - pmCoverSize) / 2.0f);
                        DrawCoverArt(state.coverArtUrl, fallback,
                                     vertPaddingX + coverOffsetPx,
                                     coverY, pmCoverSize);
                        contentX += pmCoverSize + gap;
                    }
                }
                const float contentW = static_cast<float>(width_) - contentX - vertPaddingX;
                // 横向任务栏维持原有的整条任务栏可用高度，确保频谱/提示文字
                // 精确居中；只有纵向任务栏才需要为顶部封面保留底部边距。
                const float contentH = isVerticalTaskbar_
                    ? std::max(0.0f, static_cast<float>(height_) - contentY - baseRightPadding)
                    : static_cast<float>(height_);
                if (showText) {
                    static const std::wstring kInstrumentalText = L"纯音乐，请欣赏";
                    if (textFormat_ && normalBrush_ && contentW > 10.0f && contentH > 4.0f) {
                        D2D1_RECT_F layout = D2D1::RectF(contentX, contentY,
                            contentX + contentW, contentY + contentH);
                        renderTarget_->DrawTextW(
                            kInstrumentalText.c_str(),
                            static_cast<UINT32>(kInstrumentalText.size()),
                            textFormat_.Get(), layout, normalBrush_.Get());
                    }
                } else if (SpectrumHasSignal(state.spectrumBands) && contentW > 10.0f && contentH > 4.0f) {
                    DrawSpectrumBars(state.spectrumBands, contentX, contentW,
                                     contentY, contentH, settings_.spectrumOpacity);
                }
            }
        }
    }

    // 鼠标悬停时绘制控制按钮
    if (state.isHovering) {
        DrawHoverControls(state.isPlaying);
    }

    // 拖动时绘制可见边框
    if (state.isDragging) {
        D2D1_RECT_F borderRect = D2D1::RectF(0, 0, static_cast<FLOAT>(width_), static_cast<FLOAT>(height_));
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> dragBorderBrush;
        renderTarget_->CreateSolidColorBrush(
            D2D1::ColorF(0.3f, 0.6f, 1.0f, 0.6f),
            dragBorderBrush.GetAddressOf());
        if (dragBorderBrush) {
            renderTarget_->DrawRectangle(borderRect, dragBorderBrush.Get(), 2.0f);
        }
    }

    HRESULT hr = renderTarget_->EndDraw();

    if (SUCCEEDED(hr)) {
        PresentFrame();
    } else if (hr == D2DERR_RECREATE_TARGET) {
        // 设备丢失：CreateRenderTarget 只重建 WIC 位图/渲染目标/封面缓存，
        // 画刷等 RT 依赖资源也必须用新目标重建，否则后续每帧继续绘制失败
        CreateRenderTarget();
        RecreateBrushes();
    }
}

} // namespace moekoe
