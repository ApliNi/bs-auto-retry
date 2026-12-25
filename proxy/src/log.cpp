#include "log.h"

#include <cstdarg>
#include <cstdio>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#include "common.h"

namespace Log {
namespace {

constexpr uint64_t kRotateBytes = 16ull * 1024 * 1024;
constexpr size_t kLineMax = 8192;  // 单条日志上限, JSON 负载在 4KB 处截断
constexpr size_t kProbe = 512;

std::mutex g_mutex;
HANDLE g_file = INVALID_HANDLE_VALUE;
uint64_t g_written = 0;
uint32_t g_pid = 0;
std::wstring g_path;
std::map<std::string, std::pair<uint64_t, uint64_t>> g_seen;
// 在日志文件存在之前产生的行 (loader 阶段的转发记录) 保存在这里,
// Init 成功后再写入.
std::vector<std::string> g_pending;
constexpr size_t kPendingMax = 32;

void OpenLocked() {
    g_file = CreateFileW(g_path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_file == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(g_file, &size)) g_written = static_cast<uint64_t>(size.QuadPart);
}

void RotateLocked() {
    if (g_file != INVALID_HANDLE_VALUE) CloseHandle(g_file);
    g_file = INVALID_HANDLE_VALUE;
    wchar_t stamp[32];
    swprintf_s(stamp, L".%llu", static_cast<unsigned long long>(GetTickCount64()));
    std::wstring rotated = g_path + stamp;
    MoveFileExW(g_path.c_str(), rotated.c_str(), MOVEFILE_REPLACE_EXISTING);
    g_written = 0;
    OpenLocked();
}

}  // namespace

uint64_t NowMs() { return GetTickCount64(); }

bool Init(const std::wstring& dir) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file != INVALID_HANDLE_VALUE) return true;
    if (!bspatch::EnsureDir(dir)) return false;
    g_pid = GetCurrentProcessId();
    wchar_t name[64];
    swprintf_s(name, L"bs_patch_%lu.log", g_pid);
    g_path = dir + L"\\" + name;
    OpenLocked();
    if (g_file == INVALID_HANDLE_VALUE) return false;
    for (const std::string& line : g_pending) {
        DWORD written = 0;
        if (WriteFile(g_file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr))
            g_written += written;
    }
    g_pending.clear();
    return true;
}

bool Enabled() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_file != INVALID_HANDLE_VALUE;
}

void Write(const char* fmt, ...) {
    // 绝不能让格式化或分配失败逃逸到 host.
    try {
        char probe[kProbe];
        va_list ap;
        va_start(ap, fmt);
        int n = _vsnprintf_s(probe, sizeof(probe), _TRUNCATE, fmt, ap);
        va_end(ap);

        std::string text;
        if (n >= 0) {
            text.assign(probe, static_cast<size_t>(n));
        } else {
            va_start(ap, fmt);
            const int needed = _vscprintf(fmt, ap);
            va_end(ap);
            if (needed <= 0) return;
            size_t cap = static_cast<size_t>(needed);
            if (cap > kLineMax - 128) cap = kLineMax - 128;
            std::vector<char> big(cap + 1, '\0');
            va_start(ap, fmt);
            _vsnprintf_s(big.data(), big.size(), _TRUNCATE, fmt, ap);
            va_end(ap);
            text.assign(big.data(), strnlen_s(big.data(), big.size()));
        }

        SYSTEMTIME st;
        GetLocalTime(&st);
        char head[96];
        _snprintf_s(head, sizeof(head), _TRUNCATE, "[%04u-%02u-%02u %02u:%02u:%02u.%03u] [%u:%u] ", st.wYear,
                    st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                    GetCurrentProcessId(), GetCurrentThreadId());
        std::string line(head);
        line += text;
        line += "\r\n";

        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_file == INVALID_HANDLE_VALUE) {
            if (g_pending.size() < kPendingMax) g_pending.push_back(line);
            return;
        }
        if (g_written + line.size() > kRotateBytes) {
            RotateLocked();
            if (g_file == INVALID_HANDLE_VALUE) return;
        }
        DWORD written = 0;
        if (WriteFile(g_file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr))
            g_written += written;
    } catch (...) {
        // 丢弃一行总比 host 崩溃好.
    }
}

void Flush() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file != INVALID_HANDLE_VALUE) FlushFileBuffers(g_file);
}

void Shutdown() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file != INVALID_HANDLE_VALUE) {
        CloseHandle(g_file);
        g_file = INVALID_HANDLE_VALUE;
    }
}

bool Seen(const char* category, uint64_t key, uint32_t window_ms) {
    const uint64_t now = NowMs();
    std::lock_guard<std::mutex> lock(g_mutex);
    auto& slot = g_seen[category];
    if (slot.second != 0 && slot.first == key && now - slot.second < window_ms) return false;
    slot.first = key;
    slot.second = now;
    return true;
}

}  // namespace Log
