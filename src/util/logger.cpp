// SPDX-License-Identifier: Apache-2.0
// logger.cpp - 统一日志系统实现
#include "util/logger.h"

#include "util/string_utils.h"

#include <cstdio>
#include <cstring>
#include <atomic>
#include <mutex>
#include <windows.h>

// 局部屏蔽 fopen 的 C4996 警告（本文件仅在此处使用不安全 API，其余项目已移除全局 _CRT_SECURE_NO_WARNINGS）
#pragma warning(disable: 4996)

namespace moekoe {

namespace {

std::string              g_logPath;
std::atomic<bool>        g_enabled{true};   // 默认开启，InitLogger 后由 config 覆盖
std::atomic<LogLevel>    g_minLevel{LogLevel::Info};  // 默认输出 Info 及以上级别
std::mutex g_logMutex;        // 线程安全：WebSocket 线程可能同时写日志
FILE* g_logFile = nullptr;    // 常开句柄：避免每条日志 fopen/fclose 的系统调用开销

// 日志轮转：超过此大小（字节）时备份旧日志
constexpr long long MAX_LOG_SIZE = 5 * 1024 * 1024;  // 5 MB
// 轮转检查降频：每若干次写入查一次文件大小，避免每条日志一次 GetFileAttributesExA
constexpr unsigned ROTATE_CHECK_INTERVAL = 64;
unsigned g_writesSinceRotateCheck = 0;

void RotateLogIfNeeded() {
    // 检查当前日志文件大小
    WIN32_FILE_ATTRIBUTE_DATA attrData;
    if (!::GetFileAttributesExA(g_logPath.c_str(), GetFileExInfoStandard, &attrData)) {
        return;  // 文件不存在或无权限，跳过
    }
    LARGE_INTEGER fileSize;
    fileSize.LowPart = attrData.nFileSizeLow;
    fileSize.HighPart = attrData.nFileSizeHigh;
    if (fileSize.QuadPart < MAX_LOG_SIZE) return;

    // 删除旧的备份（如果存在）
    std::string backupPath = g_logPath;
    size_t dotPos = backupPath.rfind('.');
    if (dotPos != std::string::npos) {
        backupPath.insert(dotPos, ".1");
    } else {
        backupPath += ".1";
    }
    // 轮转前必须关闭常开句柄，否则 Windows 上无法重命名正在写入的文件
    if (g_logFile) {
        std::fclose(g_logFile);
        g_logFile = nullptr;
    }
    if (!::MoveFileExA(g_logPath.c_str(), backupPath.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        // 此处已持有 g_logMutex，不能递归调用 Log()（会死锁），仅输出调试通道；
        // 轮转失败时下次写入会重新打开原文件并再次尝试轮转
        ::OutputDebugStringA("[MOEKOE] Log rotation failed\n");
    }
}

// 级别检查：低于 g_minLevel 的日志被丢弃
inline bool ShouldOutput(LogLevel level) {
    return static_cast<int>(level) >=
           static_cast<int>(g_minLevel.load(std::memory_order_relaxed));
}

// 写入时间戳前缀 [HH:MM:SS.mmm]
void WriteTimestamp(FILE* f) {
    SYSTEMTIME st;
    ::GetLocalTime(&st);
    std::fprintf(f, "[%02d:%02d:%02d.%03d] ",
                 st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
}

// 获取常开文件句柄；轮转检查降频到每 64 次写入一次
// 调用方必须已持有 g_logMutex
FILE* GetLogFile() {
    if (++g_writesSinceRotateCheck >= ROTATE_CHECK_INTERVAL) {
        g_writesSinceRotateCheck = 0;
        // 先落盘再查文件大小，避免缓冲导致轮转判断滞后；每 64 次才执行一次
        if (g_logFile) std::fflush(g_logFile);
        RotateLogIfNeeded();
    }
    if (!g_logFile) {
        g_logFile = fopen(g_logPath.c_str(), "a");
    }
    return g_logFile;
}

// 带级别前缀的内部写入：先输出时间戳 + 短前缀 [D]/[W]/[E]/[F]，再输出用户消息
void WriteWithPrefix(const char* prefix, const char* fmt, va_list args) {
    if (!g_enabled.load(std::memory_order_relaxed) || g_logPath.empty()) return;

    std::lock_guard<std::mutex> lock(g_logMutex);
    FILE* f = GetLogFile();
    if (!f) return;
    WriteTimestamp(f);
    fputs(prefix, f);
    vfprintf(f, fmt, args);
}

} // namespace

void InitLogger() {
    wchar_t exePath[MAX_PATH] = {0};
    ::GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    wchar_t* slash = wcsrchr(exePath, L'\\');
    if (slash) *slash = L'\0';
    std::wstring dir(exePath);
    std::string dirUtf8 = WideToUtf8(dir);
    if (!dirUtf8.empty()) {
        g_logPath = dirUtf8 + "\\debug.log";
    }
}

void SetLogEnabled(bool enabled) {
    g_enabled.store(enabled, std::memory_order_relaxed);
}

void SetLogLevel(LogLevel level) {
    g_minLevel.store(level, std::memory_order_relaxed);
}

std::string GetLogPath() {
    return g_logPath;
}

void LogDebug(const char* fmt, ...) {
    if (!ShouldOutput(LogLevel::Debug)) return;
    va_list args;
    va_start(args, fmt);
    WriteWithPrefix("[D] ", fmt, args);
    va_end(args);
}

void Log(const char* fmt, ...) {
    if (!g_enabled.load(std::memory_order_relaxed) || g_logPath.empty() ||
        !ShouldOutput(LogLevel::Info)) return;

    std::lock_guard<std::mutex> lock(g_logMutex);
    FILE* f = GetLogFile();
    if (!f) return;
    WriteTimestamp(f);
    va_list args;
    va_start(args, fmt);
    vfprintf(f, fmt, args);
    va_end(args);
}

void Log(const std::string& msg) {
    if (!g_enabled.load(std::memory_order_relaxed) || g_logPath.empty() ||
        !ShouldOutput(LogLevel::Info)) return;

    std::lock_guard<std::mutex> lock(g_logMutex);
    FILE* f = GetLogFile();
    if (!f) return;
    WriteTimestamp(f);
    fprintf(f, "%s", msg.c_str());
}

void LogWarn(const char* fmt, ...) {
    if (!ShouldOutput(LogLevel::Warn)) return;
    va_list args;
    va_start(args, fmt);
    WriteWithPrefix("[W] ", fmt, args);
    va_end(args);
}

void LogError(const char* fmt, ...) {
    if (!ShouldOutput(LogLevel::Error)) return;
    va_list args;
    va_start(args, fmt);
    WriteWithPrefix("[E] ", fmt, args);
    va_end(args);
}

void LogFatal(const char* fmt, ...) {
    if (!ShouldOutput(LogLevel::Fatal)) return;
    va_list args;
    va_start(args, fmt);
    WriteWithPrefix("[F] ", fmt, args);
    va_end(args);
}

// 崩溃路径专用写入：绕过 g_enabled 与 g_logMutex，不经过 CRT FILE*，
// 以 Win32 API 追加（FILE_APPEND_DATA 在 NTFS 上为原子追加），
// 供异常过滤器等崩溃上下文安全调用。
// 注意：仅在崩溃过滤器内使用；格式化在栈缓冲完成，避免堆分配。
void LogCrash(const char* fmt, ...) {
    if (g_logPath.empty()) return;

    char buf[2048];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n <= 0) return;
    if (n > static_cast<int>(sizeof(buf)) - 1) n = static_cast<int>(sizeof(buf)) - 1;

    HANDLE h = ::CreateFileA(g_logPath.c_str(), FILE_APPEND_DATA,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    SYSTEMTIME st;
    ::GetLocalTime(&st);
    char ts[32];
    int tn = snprintf(ts, sizeof(ts), "[%02d:%02d:%02d.%03d] ",
                      st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    DWORD written = 0;
    if (tn > 0) ::WriteFile(h, ts, static_cast<DWORD>(tn), &written, nullptr);
    ::WriteFile(h, buf, static_cast<DWORD>(n), &written, nullptr);
    ::CloseHandle(h);
}

} // namespace moekoe
