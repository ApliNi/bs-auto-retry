#include "common.h"

#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cwctype>

namespace bspatch {

Config g_cfg;

namespace {
HMODULE g_instance = nullptr;
}

void SetInstance(HMODULE module) { g_instance = module; }
HMODULE Instance() { return g_instance; }

std::wstring ParentDir(const std::wstring& path) {
    size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? std::wstring() : path.substr(0, pos);
}

std::wstring BaseName(const std::wstring& path) {
    size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? path : path.substr(pos + 1);
}

bool EnsureDir(const std::wstring& dir) {
    if (dir.empty()) return false;
    std::wstring acc;
    for (size_t i = 0; i <= dir.size(); ++i) {
        if (i == dir.size() || dir[i] == L'\\' || dir[i] == L'/') {
            if (!acc.empty() && acc.back() != L':') {
                if (!CreateDirectoryW(acc.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
                    return false;
            }
        }
        if (i < dir.size()) acc.push_back(dir[i]);
    }
    DWORD attrs = GetFileAttributesW(dir.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring ExpandEnv(const std::wstring& s) {
    wchar_t buf[1024];
    DWORD n = ExpandEnvironmentStringsW(s.c_str(), buf, static_cast<DWORD>(std::size(buf)));
    if (n == 0 || n > std::size(buf)) return s;
    return buf;
}

std::string Utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Utf16(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::string Trunc(const std::string& s, size_t max_len) {
    if (s.size() <= max_len) return s;
    return s.substr(0, max_len) + "...(truncated)";
}

bool IEqualsAscii(const std::wstring& a, const std::wstring& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (towlower(a[i]) != towlower(b[i])) return false;
    return true;
}

namespace {

std::wstring ReadIni(const std::wstring& ini, const wchar_t* key, const wchar_t* fallback) {
    wchar_t buf[1024];
    GetPrivateProfileStringW(L"patch", key, fallback, buf, static_cast<DWORD>(std::size(buf)), ini.c_str());
    return buf;
}

bool ReadFlag(const std::wstring& ini, const wchar_t* key, bool fallback) {
    return ReadIni(ini, key, fallback ? L"1" : L"0") == L"0" ? false : true;
}

// 手写的 ini 不能产生荒谬的调度参数: 超出 [lo, hi] 范围的值会被钳制而不是
// 拒绝, 这样即使写错也仍能留下可用的配置.
int ReadInt(const std::wstring& ini, const wchar_t* key, int fallback, int lo, int hi) {
    const std::wstring text = ReadIni(ini, key, L"");
    if (text.empty()) return fallback;
    wchar_t* end = nullptr;
    const long long value = wcstoll(text.c_str(), &end, 10);
    if (end == text.c_str()) return fallback;
    if (value < lo) return lo;
    if (value > hi) return hi;
    return static_cast<int>(value);
}

}  // namespace

Config LoadConfig(const std::wstring& dir) {
    Config cfg;
    const std::wstring ini = dir + L"\\bs_auto_retry.ini";
    if (GetFileAttributesW(ini.c_str()) != INVALID_FILE_ATTRIBUTES) {
        cfg.log_inbound = ReadFlag(ini, L"log_inbound", cfg.log_inbound);
        cfg.wrap_inbound = ReadFlag(ini, L"wrap_inbound", cfg.wrap_inbound);
        cfg.log_outbound = ReadFlag(ini, L"log_outbound", cfg.log_outbound);
        cfg.auto_retry = ReadFlag(ini, L"auto_retry", cfg.auto_retry);
        cfg.retry_max = ReadInt(ini, L"retry_max", cfg.retry_max, 0, 10);
        cfg.retry_delay_ms = ReadInt(ini, L"retry_delay_ms", cfg.retry_delay_ms, 0, 60000);
        cfg.retry_window_ms = ReadInt(ini, L"retry_window_ms", cfg.retry_window_ms, 1000, 600000);
        cfg.retry_prepare_timeout_ms =
            ReadInt(ini, L"retry_prepare_timeout_ms", cfg.retry_prepare_timeout_ms, 10000, 600000);
        cfg.fast_retry = ReadFlag(ini, L"fast_retry", cfg.fast_retry);
        cfg.fast_retry_ack_ms = ReadInt(ini, L"fast_retry_ack_ms", cfg.fast_retry_ack_ms, 500, 10000);
        cfg.notify = ReadFlag(ini, L"notify", cfg.notify);
        cfg.notify_duration_ms = ReadInt(ini, L"notify_duration_ms", cfg.notify_duration_ms, 1000, 15000);
        cfg.log_dir = ExpandEnv(ReadIni(ini, L"log_dir", L"%APPDATA%\\BambuStudio"));
        std::wstring hosts = ReadIni(ini, L"host_exe", L"bambu-studio.exe");
        size_t start = 0;
        while (start <= hosts.size()) {
            size_t comma = hosts.find(L',', start);
            std::wstring item = hosts.substr(start, comma == std::wstring::npos ? std::wstring::npos : comma - start);
            while (!item.empty() && iswspace(item.front())) item.erase(item.begin());
            while (!item.empty() && iswspace(item.back())) item.pop_back();
            if (!item.empty()) cfg.hosts.push_back(item);
            if (comma == std::wstring::npos) break;
            start = comma + 1;
        }
    } else {
        cfg.log_dir = ExpandEnv(L"%APPDATA%\\BambuStudio");
        cfg.hosts.push_back(L"bambu-studio.exe");
    }
    if (cfg.hosts.empty()) cfg.hosts.push_back(L"bambu-studio.exe");
    return cfg;
}

bool HostAllowed(const Config& cfg) {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    if (n == 0 || n >= std::size(path)) return false;
    const std::wstring exe = BaseName(std::wstring(path, n));
    for (const auto& host : cfg.hosts)
        if (IEqualsAscii(exe, host)) return true;
    return false;
}

}  // namespace bspatch
