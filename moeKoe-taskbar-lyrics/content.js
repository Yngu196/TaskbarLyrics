// content.js — 任务栏卡片的 seek 通道 + 本地 EXE 兜底通信
//
// MoeKoeMusic 1.7.2+ 不再默认开放本地 API，插件改为在 manifest 中声明
// `moekoe:apiMode` 权限，由客户端在 auto 模式下自动启动服务；端点通过
// electronAPI.getApiModeUrl() 获取（见 native-bridge.js），因此这里
// 不再需要弹窗征得用户同意，也不再改写 MoeKoeMusic 的配置。

(function () {
    // 防重复注入：同一页面被二次注入时直接跳过
    if (window.__taskbarLyricsInjected) return;
    window.__taskbarLyricsInjected = true;

    // 桌面歌词窗口的 Audio 是影子实例，不应消费 seek（HTTP 读后即清通道
    // 已有同样约束；storage 通道也必须遵守，否则主窗口可能拿不到请求）
    var isShadowLyricsPage = /lyrics/.test(location.hash || '');

    // ── 任务栏卡片拖动进度条 → 设置播放器进度 ──
    //
    // MoeKoeMusic 的播放器由 new Audio() 创建，不挂载在 DOM 上，
    // audio-bridge.js 在页面主世界包装 Audio 构造器，拿到真实实例后由
    // applySeekRequest() 通过 postMessage 直接写入 currentTime。
    // 请求来源有三条：runtime 消息、storage 变更（onChanged + 低频轮询）、
    // EXE HTTP 轮询（见下）。onChanged 是 storage 通道的低延迟主路径，
    // 轮询仅用于 Electron 下 onChanged 不触发时的兜底。
    var lastSeekPosition = -1;
    var lastSeekAt = 0;
    var lastSeekTs = 0;   // 已处理过的最新请求时间戳（防止轮询重复执行）

    // 诊断落盘：Electron 的 content script 对部分扩展 API 支持不完整，
    // 把链路关键节点写入页面 localStorage，便于从磁盘侧核查执行情况
    function mark(key, value) {
        try { localStorage.setItem(key, value); } catch (e) {}
    }

    mark('__tl_injected', 'yes-' + Date.now());

    function applySeekRequest(position, duration) {
        var target = Number(position);
        if (!isFinite(target) || target < 0) return;

        // 轮询/onChanged/tabs 三条通道可能同时到达：200ms 内同一目标只执行一次
        var now = Date.now();
        if (Math.abs(target - lastSeekPosition) < 0.01 && now - lastSeekAt < 200) return;
        lastSeekPosition = target;
        lastSeekAt = now;

        mark('__tl_seek_req', target + '|dur=' + duration + '|ts=' + now);

        // 通知主世界桥接（audio-bridge.js 已包装 Audio 构造器）
        try {
            window.postMessage({
                channel: 'taskbar-lyrics',
                type: 'seek',
                position: target
            }, '*');
            window.postMessage({ channel: 'taskbar-lyrics', type: 'ping' }, '*');
        } catch (e) {}

        // 注意：不要模拟页面进度条拖动！实测合成事件会走应用的 onProgressDragEnd，
        // 但其内部拖动位置未被合成事件更新，松手时会把拖动前的旧进度写回
        // audio.currentTime，直接覆盖掉桥接已写入的目标位置（表现为进度回跳）。
        // 直接写 currentTime 已被验证生效，应用 timeupdate 会自动同步新位置。
    }

    // storage 通道统一消费：onChanged 与轮询共用 ts 去重，避免先触发
    // onChanged 后轮询再次执行同一 seek（原轮询未更新时间戳）。
    function consumeStorageSeek(v, channel) {
        if (isShadowLyricsPage) return;
        if (!v || typeof v.position !== 'number') return;
        var ts = typeof v.ts === 'number' ? v.ts : 0;
        if (ts && ts <= lastSeekTs) return;
        if (ts) lastSeekTs = ts;
        mark('__tl_ch', channel);
        applySeekRequest(v.position, v.duration);
    }

    // 主世界回执：证明 Audio 实例已被捕获并写入 currentTime
    window.addEventListener('message', function (event) {
        if (event.source !== window) return;
        var d = event.data;
        if (!d || d.channel !== 'taskbar-lyrics') return;
        if (d.type === 'seek-ack') {
            mark('__tl_ack', 'applied=' + d.applied + '|dur=' + d.duration +
                 '|inst=' + d.instances + '|err=' + (d.error || 'none'));
        } else if (d.type === 'bridge-ready') {
            mark('__tl_bridge', 'ready|inst=' + d.instances);
        }
    });

    // 通道 A：tabs 消息（Electron 下可能拿不到 chrome.tabs，仅作低延迟补充）
    try {
        chrome.runtime.onMessage.addListener(function (msg, sender, sendResponse) {
            if (!msg || msg.type !== 'taskbarSeek') return;
            if (isShadowLyricsPage) {
                sendResponse({ success: true });
                return;
            }
            mark('__tl_ch', 'runtime-message');
            // 消息先到时推进 ts，抑制随后 storage 通道的重复执行
            lastSeekTs = Math.max(lastSeekTs, Date.now());
            applySeekRequest(msg.position, msg.duration);
            sendResponse({ success: true });
        });
    } catch (e) {}

    // 通道 B：chrome.storage.local
    // onChanged 是低延迟主路径；Electron 的 content script 中它不一定触发，
    // 因此保留低频轮询兜底（2s，而非原来的 500ms）。
    function readSeekRequest() {
        var done = function (res) {
            consumeStorageSeek(res && res.taskbarSeekRequest, 'storage-poll');
        };
        try {
            var p = chrome.storage.local.get('taskbarSeekRequest', function (res) { done(res); });
            if (p && typeof p.then === 'function') {
                p.then(function (res) { done(res); }).catch(function () {});
            }
        } catch (e) {}
    }

    try {
        chrome.storage.onChanged.addListener(function (changes, area) {
            if (area !== 'local' || !changes || !changes.taskbarSeekRequest) return;
            consumeStorageSeek(changes.taskbarSeekRequest.newValue, 'storage-onchanged');
        });
    } catch (e) {}

    // 通道 C：直接轮询 EXE HTTP 服务器（兜底主通道，与启动方式无关）
    // 背景：EXE 的 Native Host stdout 事件只有在宿主托管启动时才接通，
    // 手动/独立启动的 EXE 实例事件会全部丢失（seek 表现为回跳）。
    // 此通道由 content script 直接向 EXE HTTP 服务器轮询「待处理 seek」，
    // 端点免鉴权、只读、读后即清（安全权衡见 http_server.cpp 注释）。
    // 注意：端点是读后即清，桌面歌词窗口（#/lyrics）的 content script
    // 不得轮询，否则会把 pending 抢走而主窗口拿不到（其 Audio 是影子实例）。
    // HTTP 端点固定为插件 EXE 的本地 HTTP 服务（默认 6523）。
    // 宿主下发的 apiModeEndpoint.http 是 MoeKoeMusic API 地址，不是本插件的服务端点。
    // 若将来支持 advanced.http_server_port 自定义，需要由 EXE 单独上报插件 HTTP 端点，
    // 不能复用宿主端点。
    var httpSeekUrl = 'http://127.0.0.1:6523/seek/pending';

    function pollHttpSeek() {
        // 桌面歌词窗口不得抢走 read-once 的 pending seek（其 Audio 是影子实例）
        if (/lyrics/.test(location.hash || '')) return;
        var controller = null;
        var timer = null;
        try {
            controller = new AbortController();
            timer = setTimeout(function () { controller.abort(); }, 2000);
        } catch (e) { controller = null; }
        var opts = controller ? { signal: controller.signal } : undefined;
        fetch(httpSeekUrl, opts)
            .then(function (r) { return r.ok ? r.json() : null; })
            .then(function (d) {
                if (!d || !d.pending) return;
                mark('__tl_ch', 'http-poll');
                applySeekRequest(d.position, d.duration);
            })
            .catch(function () { /* EXE 未运行、端口未监听或请求超时 */ })
            .finally(function () { if (timer) clearTimeout(timer); });
    }

    // HTTP 是读后即清的兜底主通道，仍保持 500ms；storage 仅作 2s 低频兜底，
    // onChanged 负责低延迟。拆开频率后每页面每秒异步操作减少一半。
    setInterval(pollHttpSeek, 500);
    setInterval(readSeekRequest, 2000);

})();
