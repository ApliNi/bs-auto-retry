// 检查 Log::Write 会保留长负载, 而不是在 512 字节探测缓冲区处截断,
// 并且负载的尾部能够保留下来.

#include <windows.h>

#include <cstdio>
#include <string>

#include "log.h"

int main() {
    wchar_t dir[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    const std::wstring log_dir = std::wstring(dir) + L"bspatch-log-test";

    if (!Log::Init(log_dir)) {
        printf("[FAIL] Log::Init 拒绝 %ls\n", log_dir.c_str());
        return 1;
    }

    std::string payload(6000, 'x');
    payload += "TAIL-67890";
    Log::Write("long %s", payload.c_str());
    Log::Write("short line");
    Log::Flush();
    Log::Shutdown();

    const std::wstring path = log_dir + L"\\bs_patch_" + std::to_wstring(GetCurrentProcessId()) + L".log";
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) {
        printf("[FAIL] 无法读取 %ls\n", path.c_str());
        return 1;
    }
    std::string content;
    char buffer[4096];
    size_t got = 0;
    while ((got = fread(buffer, 1, sizeof(buffer), f)) > 0) content.append(buffer, got);
    fclose(f);
    DeleteFileW(path.c_str());

    const size_t line_end = content.find("\r\n");
    const size_t first_len = line_end == std::string::npos ? content.size() : line_end;
    printf("首行长度为 %zu 字节 (负载为 %zu)\n", first_len, payload.size());

    int failures = 0;
    if (first_len <= 512) {
        printf("[FAIL] 首行被 512 字节的探测缓冲区截断\n");
        ++failures;
    }
    if (content.find("TAIL-67890") == std::string::npos) {
        printf("[FAIL] 缺少负载尾部\n");
        ++failures;
    }
    if (content.find("short line") == std::string::npos) {
        printf("[FAIL] 缺少后续日志行\n");
        ++failures;
    }
    printf("RESULT: %s (%d 个失败)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? 1 : 0;
}
