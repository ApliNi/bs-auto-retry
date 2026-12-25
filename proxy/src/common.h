#pragma once
#include <windows.h>
#include <string>
#include <vector>

namespace bspatch {

void SetInstance(HMODULE module);
HMODULE Instance();

std::wstring ParentDir(const std::wstring& path);
std::wstring BaseName(const std::wstring& path);
bool EnsureDir(const std::wstring& dir);
std::wstring ExpandEnv(const std::wstring& s);
std::string Utf8(const std::wstring& w);
std::wstring Utf16(const std::string& s);
std::string Trunc(const std::string& s, size_t max_len);
bool IEqualsAscii(const std::wstring& a, const std::wstring& b);

struct Config {
    bool log_inbound = true;
    bool wrap_inbound = true;
    bool log_outbound = true;
    // 对静默取消的打印任务执行自动重试 (见 retry.cpp).
    bool auto_retry = true;
    int retry_max = 7;
    int retry_delay_ms = 1000;
    int retry_window_ms = 300000;
    // 重新下发后到达 PREPARE 状态的最长等待时间. 打印机仍在下载文件时会刷新
    // 该时间, 因此下载较慢不会提前结束重试.
    int retry_prepare_timeout_ms = 60000;
    // 优先回放打印机已接受过的 project_file 命令, 避免重新上传 3MF.
    bool fast_retry = true;
    int fast_retry_ack_ms = 3000;
    // 重试状态提示 (Windows 置顶浮层).
    bool notify = true;
    int notify_duration_ms = 4000;
    std::wstring log_dir;
    std::vector<std::wstring> hosts;
};

// 加载 <dir>\bs_auto_retry.ini; 文件不存在时保留默认值.
Config LoadConfig(const std::wstring& dir);
bool HostAllowed(const Config& cfg);

extern Config g_cfg;

}  // namespace bspatch
