// SPDX-License-Identifier: Apache-2.0
// config.h - 配置管理模块
//
// 职责:
//   - 加载/保存 JSON 配置文件
//   - 提供 enable / auto_start 等开关
//   - 通过注册表管理开机自启
//
#pragma once

#include <string>

#include "core/constants.h"
#include <nlohmann/json_fwd.hpp>

namespace moekoe {

struct AppearanceConfig {
    std::string highlightColor{"#4CC2FF"};
    std::string normalColor{"#333333"};
    double      normalOpacity{0.85};
    std::string fontFamily{"华文细黑"};
    int         fontSize{20};
    bool        enableKaraoke{true};
    bool        enableTranslation{true};

    // 跟唱流光：在当前演唱行的卡拉OK进度前沿绘制一道流动光晕，
    // 需要逐字歌词（逐字进度），仅作用于当前演唱行
    bool        enableSingAlongGlow{true};
    // 星尘跟唱（参考 taskbar-lyrics-displayer）：歌词下沉，五角星沿字形顶边
    // 随逐字进度跳跃旋转并带流星粒子拖尾。仅单行逐字歌词生效，与翻译显示互斥
    bool        enableStardust{true};
    // 翻译显示模式: "off"=不显示翻译 | "below"=原文下方显示(默认) | "replace"=替换原文
    std::string translationMode{"below"};

    // 卡片模式翻译显示: "off"=仅原文(不翻译) | "replace"=仅译文 | "dual"=双行显示(原-译)
    std::string cardTranslationMode{"off"};

    // 显示模式: "karaoke" (默认,现有单行卡拉OK) | "card" (卡片样式)
    std::string displayMode{"karaoke"};

    // 任务栏模式: "attach"=吸附(默认,原有顶层分层窗口)
    //             | "embed"=嵌入(Shell_TrayWnd 子窗口 + DirectComposition)
    std::string taskbarMode{"attach"};

    // 卡片模式专用字号（与 font_size 独立）
    int         cardFontSizeCurrent{18};   // 当前行字号（卡片模式）
    int         cardFontSizeNext{14};      // 下一行字号（卡片模式）

    // 卡片模式专用字体（空串时回落 fontFamily）
    std::string cardFontFamily{};

    // 卡片模式专用颜色（独立于 highlightColor / normalColor）
    std::string cardCurrentColor{"#FFFFFF"};   // 普通歌词颜色（当前行未唱部分，下一行同色）
    std::string cardHighlightColor{""};        // 高亮歌词颜色（已唱填充；空串时迁移自 highlightColor）

    // 跑马灯（长歌词滚动）配置
    bool        enableMarquee{true};           // 是否启用跑马灯
    std::string marqueeMode{"bounce"};        // bounce=滚动 / off=关闭（旧 loop 配置自动回退 bounce）
    int         marqueeDelayMs{2000};          // 歌词显示后延迟多久开始滚动（毫秒，卡片模式使用）
    float       marqueeSpeedPxPerSec{40.0f};   // 滚动速度（像素/秒）

    // 封面与布局参数（供渲染器使用）
    int         coverSize{34};                 // 封面尺寸 (dp, 会按 DPI 缩放)
    int         cardGap{8};                    // 封面与文字间距 (dp)

    // 封面开关（独立于显示模式，两种模式都可选）
    bool        enableCover{true};             // 是否显示专辑封面

    // 封面左右偏移量（dp, 负值左移/正值右移, 默认 0）
    int         coverOffsetX{0};

    // 封面圆角百分比（0=正方形, 100=圆形, 默认 17 约 6dp/34dp）
    int         coverCornerRadius{17};

    // 设置界面主题颜色: "blue"(默认,蓝) | "dark"(深色) | "light"(浅色) | "white"(白色)
    std::string settingsTheme{"blue"};

    // 卡片背景模式: "frosted" (默认,半透明毛玻璃) | "transparent" (纯透明)
    std::string cardBackgroundMode{"frosted"};

    // 单行歌词背景模式: "frosted" (默认,半透明毛玻璃) | "transparent" (纯透明)
    std::string singleLineBackgroundMode{"frosted"};

    // 卡片模式歌词显示扩展：长歌词自动加宽显示区域
    bool        cardDynamicWidth{true};

    // 卡片最大扩展比例: 0=默认(1/3), 1=50%, 2=100%
    int         cardMaxExpandRatio{0};

    // 手动窗口宽度覆盖（dp, 0=自动计算；>0 时强制窗口至少为该宽度，
    // 用于任务栏空闲区域检测异常导致窗口被压缩到过窄的场景）
    int         windowWidthOverride{0};

    // 任务栏显示位置模式: "auto"=自动跟随(默认,按活动窗口/鼠标所在显示器切换)
    //                     | "manual"=手动指定(锁定到所选显示器的任务栏,不再跟随)
    std::string displaySelectionMode{"auto"};
    // 手动指定模式下的目标显示器序号（0-based，对应设置页下拉列表顺序）
    int         manualDisplayIndex{0};

    // 歌词垂直偏移（单行/卡拉OK模式，dp，负值=上移，正值=下移）
    int         lyricOffsetY{0};

    // 双行歌词模式各行垂直偏移（dp，负值=上移，正值=下移）
    int         cardLine1OffsetY{0};  // 首行（当前行）偏移
    int         cardLine2OffsetY{0};  // 第二行（下一行）偏移

    // 纯音乐时频谱显示: "spectrum"=频谱条（默认） | "text"=显示"纯音乐，请欣赏"
    std::string spectrumMode{"spectrum"};
    // 频谱条颜色（hex，默认淡紫色 #B388FF）
    std::string spectrumColor{"#B388FF"};
    // 频谱 dB 映射上限（dBFS，越大柱子越容易到顶）
    float       spectrumDbCeil{-10.0f};
    // 频谱 dB 映射下限（dBFS，越小底部越安静也能显示）
    float       spectrumDbFloor{-62.0f};
    // 频谱条透明度 [0~1]
    float       spectrumOpacity{1.0f};
    // 频谱柱数 [8~64]
    int         spectrumNumBands{32};
    // 频谱柱宽（dp，0=自动）
    float       spectrumBarWidth{0.0f};
};

struct AdvancedConfig {
    int  websocketPort{constants::WEBSOCKET_LISTEN_PORT};
    int  httpServerPort{constants::HTTP_SERVER_PORT};
    int  refreshRateHz{constants::DEFAULT_REFRESH_RATE_HZ};
    bool debugLog{false};
    // 歌词显示模式（二选一）：
    //   false = 与任务栏绑定（默认）：全屏 / 任务栏自动隐藏时歌词跟随隐藏
    //   true  = 始终置顶：全屏 / 任务栏自动隐藏时歌词仍显示（保持最后可见位置）
    bool alwaysShowLyrics{false};
};

// 歌词窗口位置偏移（用户可拖动调整）
struct PositionConfig {
    int  offsetX{0};   // 水平偏移像素
    int  offsetY{0};   // 垂直偏移像素
    bool lockPosition{false};   // 锁定位置（禁止拖动）
    bool lockFully{false};      // 完全锁定（禁止拖动+按钮交互）
};

class Config {
public:
    Config();
    ~Config() = default;

    // 配置文件 schema 版本：当字段重命名/删除时递增，
    // Load 时据此判断是否需要执行迁移逻辑。
    static constexpr int kSchemaVersion = 2;

    // 加载配置文件（不存在时使用默认值并写盘）
    bool Load();

    // 保存到磁盘（内容未变化时跳过写盘）
    bool Save() const;

    // ---- 开关 ----
    bool IsEnabled()    const { return enabled_; }
    bool IsAutoStart()  const { return autoStart_; }
    void SetEnabled(bool v)   { enabled_ = v; }
    // 设置并立即写注册表；返回注册表操作是否成功
    bool SetAutoStart(bool v);

    // ---- 配置子结构 ----
    const AppearanceConfig& Appearance() const { return appearance_; }
    const AdvancedConfig&   Advanced()   const { return advanced_; }
    const PositionConfig&   Position()   const { return position_; }
    AppearanceConfig&       MutableAppearance() { return appearance_; }
    AdvancedConfig&         MutableAdvanced()   { return advanced_; }
    PositionConfig&         MutablePosition()   { return position_; }

    // 左/右侧任务栏与上/下任务栏使用独立的位置配置。返回 true 表示已切换。
    bool SwitchTaskbarOrientation(bool vertical);

    // ---- 路径 ----
    static std::string GetConfigPath();

    // ---- 导入导出 ----
    // 导出当前配置到指定文件
    bool ExportToFile(const std::string& path) const;
    // 从指定文件导入配置（覆盖当前值并保存）
    bool ImportFromFile(const std::string& path);
    // 重置为默认值并保存
    bool ResetToDefaults();

    // ---- 鉴权 Token ----
    // 从注册表 HKCU\Software\MoeKoeMusic\TaskbarLyrics\authToken 读取；
    // 首次调用时生成 UUID（RPC 随机源）并持久化。生成失败返回空串。
    static std::string GetAuthToken();
    // 安全 token 不可用时为 true。调用方（HTTP Server）必须拒绝启动，
    // 不允许回退到可预测的 MachineGuid 哈希或硬编码 token。
    static bool IsUsingFallbackToken();

private:
    // Save/Export 共用的序列化；Load/Import 共用的反序列化。
    // includePosition=false 表示导入，不覆盖与本机显示器绑定的位置配置。
    nlohmann::json ToJson() const;
    void FromJson(const nlohmann::json& j, bool includePosition);

    // 对文件加载、导入和运行时编辑统一执行范围校验。
    void NormalizeValues();

    // 注册表 Run 键方案
    bool SetAutoStartRegistry(bool enable);
    static std::string GetAutoStartRegistryKey();
    // 任务计划程序方案（自启的备选/主推方式，避开杀毒软件对 Run 键的拦截）
    bool SetAutoStartTaskScheduler(bool enable);
    // 启动文件夹快捷方式方案
    bool SetAutoStartStartupFolder(bool enable);

    bool             enabled_{true};
    bool             autoStart_{false};
    AppearanceConfig appearance_;
    AdvancedConfig   advanced_;
    PositionConfig   position_;
    PositionConfig   horizontalPosition_;
    PositionConfig   verticalPosition_;
    bool             activeVerticalProfile_{false};

    // Save() 跳过内容未变化的写盘：记录上次成功保存的序列化结果。
    // mutable 使 const 的 Save() 也能更新；不参与序列化。
    mutable std::string lastSavedJson_;
};

} // namespace moekoe
