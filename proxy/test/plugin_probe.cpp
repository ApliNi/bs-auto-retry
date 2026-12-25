// 证明代理的 KERNEL32!GetProcAddress 钩子确实拦截了宿主的插件查找:
// 以宿主自己的导入槽位作为调用方.
//
// 该探针加载真实的 bambu_networking.dll (不创建 agent, 也不发送任何数据),
// 通过被钩住的槽位解析被包装的名称, 并与插件的原始导出地址进行比较.

#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

#include "pe_image.h"

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
    printf("[%s] %s\n", ok ? "  OK" : "FAIL", what);
    if (!ok) ++g_failures;
}

std::string ReadText(const std::wstring& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return std::string();
    std::string content;
    char buffer[8192];
    DWORD got = 0;
    while (ReadFile(file, buffer, sizeof(buffer), &got, nullptr) && got) content.append(buffer, got);
    CloseHandle(file);
    return content;
}

size_t CountOf(const std::string& haystack, const char* needle) {
    size_t count = 0;
    for (size_t pos = haystack.find(needle); pos != std::string::npos; pos = haystack.find(needle, pos + 1))
        ++count;
    return count;
}

std::wstring Env(const wchar_t* name) {
    wchar_t buffer[32768];
    const DWORD len = GetEnvironmentVariableW(name, buffer, static_cast<DWORD>(_countof(buffer)));
    return len ? std::wstring(buffer, len) : std::wstring();
}

struct Expect {
    const char* name;
    bool wrapped;
};

}  // namespace

int main() {
    wchar_t self[MAX_PATH];
    const DWORD self_len = GetModuleFileNameW(nullptr, self, static_cast<DWORD>(_countof(self)));
    const std::wstring log_dir = std::wstring(self, self_len).substr(0, std::wstring(self, self_len).rfind(L'\\'));

    const std::wstring app_dir = L"C:\\Program Files\\Bambu Studio";
    const std::wstring host_dll = app_dir + L"\\BambuStudio.dll";
    const std::wstring plugin_path = Env(L"APPDATA") + L"\\BambuStudio\\plugins\\bambu_networking.dll";
    if (GetFileAttributesW(plugin_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        printf("插件未安装: %ls\n", plugin_path.c_str());
        printf("RESULT: SKIPPED (本机没有安装插件)\n");
        return 0;
    }

    // 宿主在运行时从自己所在目录解析 TK*.dll / av*.dll.
    SetCurrentDirectoryW(app_dir.c_str());
    const std::wstring path_env = app_dir + L";" + Env(L"PATH");
    SetEnvironmentVariableW(L"PATH", path_env.c_str());

    HMODULE host = LoadLibraryExW(host_dll.c_str(), nullptr, 0);
    if (!host) {
        printf("LoadLibraryExW(%ls) 调用失败: %lu\n", host_dll.c_str(), GetLastError());
        return 1;
    }
    printf("宿主模块  : %p\n", static_cast<void*>(host));
    printf("等待 8 秒让代理线程运行 ...\n");
    Sleep(8000);

    // 询问宿主自己的导入槽位: 这才是宿主代码实际调用的指针, 也就是钩子,
    // 而不是进程范围的 GetProcAddress.
    Pe::Image host_image;
    if (!host_image.Parse(host)) {
        printf("[FAIL] 无法解析宿主映像\n");
        return 1;
    }
    void** slot = host_image.FindIatSlot("KERNEL32.dll", "GetProcAddress");
    if (!slot) {
        printf("[FAIL] 宿主导入表中未找到 KERNEL32!GetProcAddress\n");
        return 1;
    }
    FARPROC(*host_gpa)(HMODULE, LPCSTR) = reinterpret_cast<FARPROC(*)(HMODULE, LPCSTR)>(*slot);
    const FARPROC kernel_gpa = GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetProcAddress");
    printf("宿主 GetProcAddress 槽位 = %p, kernel32 导出 = %p\n", reinterpret_cast<void*>(host_gpa),
           reinterpret_cast<void*>(kernel_gpa));
    Check(reinterpret_cast<void*>(host_gpa) != reinterpret_cast<void*>(kernel_gpa),
          "宿主导入槽位指向代理钩子");

    HMODULE plugin = LoadLibraryExW(plugin_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!plugin) {
        printf("[FAIL] 无法加载 %ls (%lu)\n", plugin_path.c_str(), GetLastError());
        return 1;
    }
    printf("插件模块: %p\n", static_cast<void*>(plugin));
    Check(true, "插件已加载, 未创建 agent");

    // msimg32.dll 就是代理: 它被 BambuStudio.dll (以及本探针的宿主路径)
    // 导入, 因此该名称的模块是我们的, 而不是 System32 的.
    HMODULE proxy = GetModuleHandleW(L"msimg32.dll");
    Pe::Image proxy_image;
    const bool proxy_ok = proxy && proxy_image.Parse(proxy);
    Check(proxy_ok, "msimg32.dll (代理) 已映射到本进程");
    if (!proxy_ok) return 1;

    const Expect kExpect[] = {
        {"bambu_network_start_local_print", true},   {"bambu_network_start_print", true},
        {"bambu_network_send_message_to_printer", true},
        {"bambu_network_send_message", true},
        {"bambu_network_set_on_local_message_fn", true}, {"bambu_network_set_on_message_fn", true},
        {"bambu_network_is_server_connected", true},
        {"bambu_network_start_local_print_with_record", true},
        {"bambu_network_destroy_agent", true},
    };

    for (const Expect& entry : kExpect) {
        FARPROC hooked = host_gpa(plugin, entry.name);
        FARPROC real = GetProcAddress(plugin, entry.name);
        const size_t offset = reinterpret_cast<uint8_t*>(hooked) - proxy_image.Base();
        const bool in_proxy = hooked && proxy_image.Contains(static_cast<uint32_t>(offset), 1);
        printf("%-46s hooked=%p real=%p %s\n", entry.name, reinterpret_cast<void*>(hooked),
               reinterpret_cast<void*>(real), entry.wrapped ? (in_proxy ? "位于 msimg32.dll 内" : "不在 msimg32.dll 内")
                                                            : (hooked == real ? "未包装 (符合预期)" : "已包装"));
        char label[160];
        snprintf(label, sizeof(label), "%s 由插件导出", entry.name);
        Check(real != nullptr, label);
        snprintf(label, sizeof(label), "%s %s", entry.name,
                 entry.wrapped ? "被代理包装" : "保持未包装");
        Check(entry.wrapped ? (hooked && in_proxy && hooked != real) : (hooked == real), label);
    }

    // 按序号查找以 MAKEINTRESOURCE 形式到达: 钩子必须原样透传,
    // 而不是把这个整数当作名称处理.
    const FARPROC ordinal_real = GetProcAddress(plugin, MAKEINTRESOURCEA(1));
    const FARPROC ordinal_hooked = host_gpa(plugin, MAKEINTRESOURCEA(1));
    printf("序号 #1    : hooked=%p real=%p\n", reinterpret_cast<void*>(ordinal_hooked),
           reinterpret_cast<void*>(ordinal_real));
    Check(ordinal_hooked == ordinal_real, "按序号查找原样透传");

    // 不在包装表中的导出必须原样透传, 并在日志里留下 "(not wrapped)".
    const FARPROC plain = host_gpa(plugin, "bambu_network_get_version");
    Check(plain == GetProcAddress(plugin, "bambu_network_get_version"), "未包装的导出原样透传");

    const std::wstring log_path = log_dir + L"\\bs_patch_" + std::to_wstring(GetCurrentProcessId()) + L".log";
    const std::string log = ReadText(log_path);
    const size_t wrappers = CountOf(log, "wrapper=");
    printf("日志: %ls (%zu 字节, %zu 条带包装的解析记录)\n", log_path.c_str(), log.size(), wrappers);
    Check(wrappers >= 8, "每个被包装的名称都在日志中记录了 resolve ... wrapper=");
    Check(log.find("resolve bambu_network_get_version") != std::string::npos &&
              log.find("(not wrapped)") != std::string::npos,
          "日志记录了未包装的解析");

    FreeLibrary(plugin);
    printf("RESULT: %s (%d 个失败)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    fflush(stdout);
    ExitProcess(g_failures ? 1 : 0);
}
