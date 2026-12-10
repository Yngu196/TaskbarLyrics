// SPDX-License-Identifier: Apache-2.0
// lyrics_parser.cpp - 歌词解析与同步实现
#include "lyrics/lyrics_parser.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <regex>
#include <sstream>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace moekoe {

namespace {

/// 高精度本地时钟（秒），基于 QueryPerformanceCounter
double GetWallTimeSeconds() {
    static const LARGE_INTEGER freq = []{
        LARGE_INTEGER f;
        ::QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER counter;
    ::QueryPerformanceCounter(&counter);
    return static_cast<double>(counter.QuadPart) / static_cast<double>(freq.QuadPart);
}

// seek 后抑制旧进度回传的时长；超过该时长则不再抑制（防止桥接失败时永久忽略）
constexpr double kSeekSettleTimeoutSec = 1.5;
// 回传时间与 seek 目标相差在此范围内视为播放器已完成 seek
constexpr double kSeekSettleToleranceSec = 0.75;

} // namespace

void LyricsParser::UpdateLyrics(const LyricsData& data) {
    std::lock_guard<std::mutex> lock(mutex_);
    lyrics_ = data;

    // 纯音乐判定只随歌词内容变化：在这里算一次并缓存，
    // 避免 GetCurrentRenderState() 每帧遍历全部歌词行做字符串查找
    allInstrumental_ = false;
    if (lyrics_.valid && !lyrics_.lines.empty()) {
        bool hasNonEmptyLine = false;
        bool allInstrumental = true;
        for (const auto& line : lyrics_.lines) {
            if (line.text.empty()) continue;
            hasNonEmptyLine = true;
            if (line.text.find("纯音乐") == std::string::npos &&
                line.text.find("Instrumental") == std::string::npos &&
                line.text.find("instrumental") == std::string::npos) {
                allInstrumental = false;
                break;
            }
        }
        // 存在非空文本行且全部为纯音乐标记时才视为纯音乐；
        // 全部文本为空（如仅字符时间轴）不应被误判
        allInstrumental_ = allInstrumental && hasNonEmptyLine;
    }
}

void LyricsParser::UpdatePlayerState(const PlayerState& state) {
    std::lock_guard<std::mutex> lock(mutex_);

    // 保存本地进度：seek 抑制期内若回传的是旧时间，需要用它恢复
    const double localTime = state_.currentTime;

    // 总时长只在切歌时变化；playerState 消息通常不带 duration，
    // 因此缓存最近一次有效值，避免卡片进度条总时长被清空
    if (state.duration > 0.0) lastDuration_ = state.duration;

    // MoeKoeMusic 的进度更新消息只含 playing/time，不含歌曲元数据
    //（song/cover 均为空）：保留上一次的非空值，避免封面/歌名被清空
    const bool hasMeta = !state.songTitle.empty() || !state.songName.empty() ||
                         !state.artist.empty() || !state.coverArtUrl.empty();
    if (!hasMeta && !lastSongTitle_.empty()) {
        PlayerState merged = state;
        merged.songTitle   = lastSongTitle_;
        merged.songName    = lastSongName_;
        merged.artist      = lastArtist_;
        merged.coverArtUrl = lastCoverArtUrl_;
        state_ = merged;
    } else {
        // 判断是否仍是同一首歌：playerState 的 songTitle 可能只含歌名、
        // 而歌词消息的 songTitle 含“歌名 - 歌手”，因此需做前缀兼容比较，
        // 避免因缺少 artist 而清掉上一帧已解析出的歌手。
        bool sameTrack = false;
        if (!state.songName.empty() && !lastSongName_.empty()) {
            sameTrack = (state.songName == lastSongName_);
        } else if (!state.songTitle.empty() && !lastSongTitle_.empty()) {
            sameTrack = state.songTitle == lastSongTitle_ ||
                        state.songTitle.rfind(lastSongName_ + " - ", 0) == 0 ||
                        lastSongTitle_.rfind(state.songTitle + " - ", 0) == 0;
        } else if (!state.coverArtUrl.empty() && !lastCoverArtUrl_.empty()) {
            sameTrack = (state.coverArtUrl == lastCoverArtUrl_);
        } else if (lastSongTitle_.empty()) {
            sameTrack = true;  // 首次收到元数据
        }

        if (!sameTrack) {
            // 新曲目：丢弃上一首的元数据，避免短暂显示错误的歌手
            lastSongTitle_.clear();
            lastSongName_.clear();
            lastArtist_.clear();
            lastCoverArtUrl_.clear();
        }
        state_ = state;
        if (sameTrack) {
            if (state_.songTitle.empty())   state_.songTitle   = lastSongTitle_;
            if (state_.songName.empty())    state_.songName    = lastSongName_;
            if (state_.artist.empty())      state_.artist      = lastArtist_;
            if (state_.coverArtUrl.empty()) state_.coverArtUrl = lastCoverArtUrl_;
        }
        if (!state_.songTitle.empty()) {
            lastSongTitle_   = state.songTitle.empty() ? state_.songTitle : state.songTitle;
        }
        if (!state_.songName.empty()) {
            lastSongName_    = state_.songName;
        }
        if (!state_.artist.empty()) {
            lastArtist_      = state_.artist;
        }
        if (!state_.coverArtUrl.empty()) {
            lastCoverArtUrl_ = state_.coverArtUrl;
        }
    }

    state_.duration = lastDuration_;

    // seek 抑制窗口：seek 请求经 EXE→扩展→页面 异步传递期间，回传的
    // playerState 仍是旧进度。若直接采用会让进度/歌词瞬间跳回原位置。
    //  - 回传已接近目标：说明播放器完成 seek，正常采用并结束抑制
    //  - 仍在窗口期内且明显偏离目标：保留本地时间，且不重置推算基准
    if (seekSuppressUntil_ > 0.0) {
        const double now = GetWallTimeSeconds();
        const bool settled =
            std::fabs(state_.currentTime - seekTarget_) <= kSeekSettleToleranceSec;
        if (!settled && now < seekSuppressUntil_) {
            state_.currentTime = localTime;
            return;
        }
        seekSuppressUntil_ = 0.0;
        seekTarget_ = -1.0;
    }

    // 记录本地高精度时钟，用于 GetCurrentRenderState() 中推算时间
    lastUpdateWallTime_ = GetWallTimeSeconds();
}

void LyricsParser::SeekTo(double seconds) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (seconds < 0.0) seconds = 0.0;
    if (state_.duration > 0.0) {
        seconds = std::clamp(seconds, 0.0, state_.duration);
    }
    state_.currentTime = seconds;
    // 重置插值基准：否则 GetCurrentRenderState() 会把旧时间差叠加到目标位置上
    lastUpdateWallTime_ = GetWallTimeSeconds();

    // 进入抑制窗口：在播放器真正完成 seek 前，忽略与目标差距较大的旧进度回传
    seekTarget_ = seconds;
    seekSuppressUntil_ = lastUpdateWallTime_ + kSeekSettleTimeoutSec;
}

bool LyricsParser::HasLyrics() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return lyrics_.valid && !lyrics_.lines.empty();
}

bool LyricsParser::IsPlaying() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_.isPlaying;
}

int LyricsParser::FindLineIndex(double currentTimeSec) const {
    // 优先使用 characters 数组的 startTime（字符级精确同步）
    // 若 characters 为空则回退到 line 级别的 startTime（来自 LRC 行标签）
    const int64_t tMs = static_cast<int64_t>(currentTimeSec * 1000.0);
    const int n = static_cast<int>(lyrics_.lines.size());
    int lo = 0, hi = n - 1, best = -1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        const auto& line = lyrics_.lines[mid];

        // 获取该行的起始时间：优先 characters，回退到 line.startTime
        int64_t startMs = 0;
        if (!line.characters.empty()) {
            startMs = line.characters.front().startTime;
        } else {
            startMs = line.startTime;  // LRC 行级时间戳
        }

        if (startMs <= tMs) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return best;
}

RenderState LyricsParser::GetCurrentRenderState() const {
    RenderState out;
    FillCurrentRenderState(out);
    return out;
}

void LyricsParser::FillCurrentRenderState(RenderState& out) const {
    std::lock_guard<std::mutex> lock(mutex_);

    // 复用缓冲：显式重置所有"有则赋值、无则保持默认"的字段，保证与全新对象等价
    out.currentLineIndex = -1;
    out.progress         = 0.0;
    out.charProgress     = 0.0;
    out.currentLine.clear();
    out.currentTranslated.clear();
    out.nextLine.clear();
    out.nextTranslated.clear();

    out.isPlaying   = state_.isPlaying;
    // 封面/歌曲名属于播放器状态，与歌词是否存在无关：
    // 纯音乐（无歌词或全部为纯音乐占位行）也必须透传给渲染层，
    // 否则永远拿不到 coverArtUrl/songName，只能显示 '?' 占位封面。
    out.coverArtUrl = state_.coverArtUrl;
    out.songName    = state_.songName;
    out.songTitle   = state_.songTitle;
    out.artist      = state_.artist;
    out.duration    = state_.duration;

    // ── 本地时钟推算：播放状态下用本地时间插值 currentTime ──
    // 目的：即使 playerState 消息频率低（如每秒一次），progress 也能每帧平滑推进
    // 原理：estimatedTime = lastReceivedTime + (localNow - localThen)
    double effectiveTime = state_.currentTime;
    if (state_.isPlaying && lastUpdateWallTime_ > 0.0) {
        const double elapsed = GetWallTimeSeconds() - lastUpdateWallTime_;
        // 限定最大插值 10 秒，防止异常（睡眠恢复、debug 断点等）导致时间狂奔
        if (elapsed > 0.0 && elapsed < 10.0) {
            effectiveTime = state_.currentTime + elapsed;
        }
    }
    out.currentTime = effectiveTime;

    if (!lyrics_.valid || lyrics_.lines.empty()) {
        out.hasLyrics = false;
        return;
    }
    out.hasLyrics = true;

    // 纯音乐判定已在 UpdateLyrics 时缓存；若是纯音乐则视为无歌词，
    // 交由上层渲染频谱而非文字
    if (allInstrumental_) {
        out.hasLyrics = false;
        return;
    }

    const int idx = FindLineIndex(effectiveTime);
    if (idx < 0) {
        // 进度在第一行之前 → 兜底：返回第一行（独立模式 currentTime=0 时触发）
        if (!lyrics_.lines.empty()) {
            const auto& line = lyrics_.lines[0];
            out.currentLineIndex = 0;
            out.currentLine      = line.text;
            out.currentTranslated= line.translated;
        }
        return;
    }

    const auto& line = lyrics_.lines[idx];
    out.currentLineIndex = idx;
    out.currentLine      = line.text;
    out.currentTranslated= line.translated;

    // 卡片模式：输出下一行歌词预览 + 翻译
    if (idx + 1 < static_cast<int>(lyrics_.lines.size())) {
        out.nextLine = lyrics_.lines[idx + 1].text;
        out.nextTranslated = lyrics_.lines[idx + 1].translated;
    }

    // 在该行内计算字符级进度
    if (!line.characters.empty()) {
        const int64_t tMs = static_cast<int64_t>(effectiveTime * 1000.0);
        const auto& chars = line.characters;
        // 找到 tMs 落入哪个字符
        int charIdx = -1;
        for (size_t i = 0; i < chars.size(); ++i) {
            if (tMs >= chars[i].startTime && tMs <= chars[i].endTime) {
                charIdx = static_cast<int>(i);
                break;
            }
            if (tMs > chars[i].endTime &&
                (i + 1 >= chars.size() || tMs < chars[i + 1].startTime)) {
                charIdx = static_cast<int>(i);
                break;
            }
        }
        if (charIdx < 0) {
            if (tMs < chars.front().startTime) charIdx = -1;
            else charIdx = static_cast<int>(chars.size()) - 1;
        }

        if (charIdx < 0) {
            out.progress = 0.0;
        } else if (static_cast<size_t>(charIdx) >= chars.size() - 1) {
            // 最后一个字符: 与其他字符一样的平滑插值
            const auto& cur = chars[chars.size() - 1];
            const int64_t dur = std::max<int64_t>(1, cur.endTime - cur.startTime);
            const double inside = std::clamp(
                static_cast<double>(tMs - cur.startTime) / static_cast<double>(dur),
                0.0, 1.0);
            out.progress = (static_cast<double>(chars.size() - 1) + inside) /
                           static_cast<double>(chars.size());
            out.charProgress = inside;
        } else {
            // 进度 = (已唱完整字符数 + 当前字符内进度) / 总字符数
            const auto& cur = chars[charIdx];
            const int64_t dur = std::max<int64_t>(1, cur.endTime - cur.startTime);
            const double inside = std::clamp(
                static_cast<double>(tMs - cur.startTime) / static_cast<double>(dur),
                0.0, 1.0);
            out.progress = (static_cast<double>(charIdx) + inside) /
                           static_cast<double>(chars.size());
            out.charProgress = inside;
        }
    } else {
        // 没有逐字时间轴 -> 使用整行
        if (!line.text.empty()) {
            out.progress = 0.0; // 简化: 整行一次性显示
        }
    }

    return;
}

// ---- LRC 解析(备用方案，支持双语) ----
std::vector<LyricsParser::LrcLine> LyricsParser::ParseLRC(const std::string& lrcContent) {
    std::vector<LrcLine> result;
    static const std::regex pattern(R"(\[(\d{2}):(\d{2})\.(\d{2,3})\](.*))");
    std::istringstream stream(lrcContent);
    std::string line;
    std::smatch match;

    // 临时存储：先收集所有行，再合并同时间戳的行（双语 LRC）
    struct TempLine {
        double      timeSec;
        std::string text;
    };
    std::vector<TempLine> temp;

    while (std::getline(stream, line)) {
        if (std::regex_match(line, match, pattern)) {
            int    minutes = std::stoi(match[1].str());
            int    seconds = std::stoi(match[2].str());
            double frac    = 0.0;
            const std::string msStr = match[3].str();
            if (msStr.length() == 3) {
                frac = std::stoi(msStr) / 1000.0;
            } else {
                frac = std::stoi(msStr) / 100.0;
            }
            std::string content = match[4].str();

            // 检测斜杠分隔的双语格式: "原文 / 翻译"
            // 使用 " / " (前后空格) 作为分隔符以避免误切
            auto slashPos = content.find(" / ");
            if (slashPos != std::string::npos) {
                std::string original  = content.substr(0, slashPos);
                std::string trans     = content.substr(slashPos + 3);
                double t = minutes * 60 + seconds + frac;
                result.push_back({t, original, trans});
                continue;
            }

            temp.push_back({minutes * 60 + seconds + frac, content});
        }
    }

    // 对临时行排序后合并同时间戳的行（原文+翻译配对）
    std::sort(temp.begin(), temp.end(),
              [](const TempLine& a, const TempLine& b) { return a.timeSec < b.timeSec; });

    for (size_t i = 0; i < temp.size(); ++i) {
        // 检查下一行是否有相同时间戳（双语 LRC 的常见格式）
        if (i + 1 < temp.size() &&
            std::abs(temp[i].timeSec - temp[i + 1].timeSec) < 0.001) {
            // 相同时间戳：第一行为原文，第二行为翻译
            result.push_back({temp[i].timeSec, temp[i].text, temp[i + 1].text});
            ++i; // 跳过翻译行
        } else {
            result.push_back({temp[i].timeSec, temp[i].text, ""});
        }
    }

    // 最终按时间排序
    std::sort(result.begin(), result.end(),
              [](const LrcLine& a, const LrcLine& b) { return a.timeSec < b.timeSec; });
    return result;
}

} // namespace moekoe
