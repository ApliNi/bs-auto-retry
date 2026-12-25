// 在不运行切片软件主程序的情况下加载 BambuStudio.dll, 并报告代理安装的内容:
// IAT 钩子, msimg32.dll 转发, 日志文件.

#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

namespace {

// 参考 DLL 的所有导出. 代理必须暴露全部五个, 而不仅是 BambuStudio.dll 导入的
// 那两个, 因为其他模块会按名称加载 msimg32.dll, 并从中解析
// vSetDdrawflag/DllInitialize.
const char* const kExportNames[] = {"AlphaBlend", "DllInitialize", "GradientFill", "TransparentBlt",
                                    "vSetDdrawflag"};

// SDK 头文件未声明 (它通过导入库按名称解析); 代理只是转发它,
// 因此原型并不重要.
extern "C" void WINAPI vSetDdrawflag(void);

int g_failures = 0;
BOOL g_blend = TRUE;

void Check(bool ok, const char* what) {
    printf("[%s] %s\n", ok ? " OK " : "FAIL", what);
    if (!ok) ++g_failures;
}

// 已映射映像的地址范围, 用于判断解析到的导出归属于哪个模块.
struct Range {
    uintptr_t begin = 0;
    uintptr_t end = 0;
    bool Contains(uintptr_t p) const { return p >= begin && p < end; }
};

Range ImageRange(HMODULE module) {
    Range range;
    if (!module) return range;
    const auto* base = reinterpret_cast<const uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    range.begin = reinterpret_cast<uintptr_t>(base);
    range.end = range.begin + nt->OptionalHeader.SizeOfImage;
    return range;
}

// 模块内某个 DLL 的导入描述符.
const IMAGE_IMPORT_DESCRIPTOR* FindImport(HMODULE module, const char* dll_name) {
    auto* base = reinterpret_cast<uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
    for (auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); desc->Name;
         ++desc) {
        const char* dll = reinterpret_cast<const char*>(base + desc->Name);
        if (_stricmp(dll, dll_name) == 0) return desc;
    }
    return nullptr;
}

// 模块内某个导入函数的 IAT 槽位.
void** FindImportSlot(HMODULE module, const char* dll_name, const char* func_name) {
    auto* base = reinterpret_cast<uint8_t*>(module);
    const IMAGE_IMPORT_DESCRIPTOR* desc = FindImport(module, dll_name);
    if (!desc) return nullptr;
    const DWORD names = desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk;
    auto* thunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + desc->FirstThunk);
    const auto* lookup = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + names);
    for (size_t i = 0; lookup[i].u1.AddressOfData; ++i) {
        if (IMAGE_SNAP_BY_ORDINAL64(lookup[i].u1.Ordinal)) continue;
        const auto* hint = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + lookup[i].u1.AddressOfData);
        if (strcmp(reinterpret_cast<const char*>(hint->Name), func_name) == 0)
            return reinterpret_cast<void**>(&thunk[i].u1.Function);
    }
    return nullptr;
}

std::vector<std::string> ImportNames(HMODULE module, const char* dll_name) {
    std::vector<std::string> names;
    auto* base = reinterpret_cast<uint8_t*>(module);
    const IMAGE_IMPORT_DESCRIPTOR* desc = FindImport(module, dll_name);
    if (!desc) return names;
    const DWORD names_rva = desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk;
    const auto* lookup = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + names_rva);
    for (size_t i = 0; lookup[i].u1.AddressOfData; ++i) {
        if (IMAGE_SNAP_BY_ORDINAL64(lookup[i].u1.Ordinal)) {
            names.push_back("#" + std::to_string(IMAGE_ORDINAL64(lookup[i].u1.Ordinal)));
            continue;
        }
        const auto* hint = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + lookup[i].u1.AddressOfData);
        names.push_back(reinterpret_cast<const char*>(hint->Name));
    }
    return names;
}

bool Has(const std::vector<std::string>& names, const char* name) {
    for (const std::string& n : names)
        if (n == name) return true;
    return false;
}

std::wstring ModulePath(HMODULE module) {
    wchar_t buf[MAX_PATH];
    const DWORD len = GetModuleFileNameW(module, buf, static_cast<DWORD>(_countof(buf)));
    return len ? std::wstring(buf, len) : std::wstring();
}

std::wstring LogPath(const std::wstring& dir) {
    wchar_t name[64];
    swprintf_s(name, L"bs_patch_%lu.log", GetCurrentProcessId());
    const std::wstring path = dir + L"\\" + name;
    return GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES ? std::wstring() : path;
}

// 代理一直保持日志句柄打开, 因此目录项大小可能落后于已追加的数据;
// 直接读取字节, 而不要信任 ftell.
std::string ReadLog(const std::wstring& path, size_t max_len) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        printf("     无法打开日志: 错误 %lu\n", GetLastError());
        return {};
    }
    std::string out(max_len, '\0');
    DWORD got = 0;
    const bool ok = ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) != 0;
    LARGE_INTEGER size{};
    GetFileSizeEx(h, &size);
    CloseHandle(h);
    printf("     磁盘上的日志大小=%lld, ReadFile 成功=%d, 字节数=%lu\n", static_cast<long long>(size.QuadPart), ok,
           got);
    out.resize(ok ? got : 0);
    return out;
}

// 触发异常的调用会被报告为 FAIL, 而不是把测试拖垮; 转发器的全部意义
// 就在于错误的原始函数永不导致宿主崩溃.
bool CallBlend() {
    __try {
        BLENDFUNCTION blend{};
        blend.BlendOp = AC_SRC_OVER;
        blend.SourceConstantAlpha = 255;
        g_blend = AlphaBlend(nullptr, 0, 0, 0, 0, nullptr, 0, 0, 0, 0, blend);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CallSetDdrawFlag() {
    __try {
        vSetDdrawflag();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    const std::wstring app_dir = argc > 1 ? argv[1] : L"C:\\Program Files\\Bambu Studio";
    const std::wstring self_dir = [&] {
        wchar_t buf[MAX_PATH];
        GetModuleFileNameW(nullptr, buf, MAX_PATH);
        std::wstring s(buf);
        const size_t pos = s.find_last_of(L"\\/");
        return s.substr(0, pos);
    }();

    SetCurrentDirectoryW(app_dir.c_str());
    // BambuStudio.dll 的依赖 (TK*, av*, gmp) 位于应用目录中.
    std::wstring path_env;
    {
        wchar_t old[MAX_PATH * 8];
        DWORD n = GetEnvironmentVariableW(L"PATH", old, static_cast<DWORD>(_countof(old)));
        path_env = app_dir + L";";
        if (n) path_env.append(old, n);
    }
    SetEnvironmentVariableW(L"PATH", path_env.c_str());

    printf("应用目录: %ls\n自身目录: %ls\n", app_dir.c_str(), self_dir.c_str());

    // --- msimg32.dll 转发 ---------------------------------------------
    // test_host.exe 导入了 msimg32.dll, 因此加载器在 main 运行之前就从 exe
    // 所在目录解析了它: 放在宿主旁边的 msimg32.dll 优先于 System32 中的版本,
    // 而 BambuStudio.dll 自己的 MSIMG32 导入会复用该模块.
    HMODULE proxy = GetModuleHandleW(L"msimg32.dll");
    const std::wstring proxy_path = ModulePath(proxy);
    printf("代理    : %ls (%p)\n", proxy_path.c_str(), static_cast<void*>(proxy));
    Check(proxy != nullptr, "msimg32.dll 已映射到进程中");
    Check(_wcsicmp(proxy_path.c_str(), (self_dir + L"\\msimg32.dll").c_str()) == 0,
          "msimg32.dll 从 exe 所在目录加载, 而不是从 System32");

    HMODULE orig = GetModuleHandleW(L"msimg32_orig.dll");
    const std::wstring orig_path = ModulePath(orig);
    printf("原始模块: %ls (%p)\n", orig_path.c_str(), static_cast<void*>(orig));
    Check(orig != nullptr, "代理自身加载了 msimg32_orig.dll");
    Check(_wcsicmp(orig_path.c_str(), (self_dir + L"\\msimg32_orig.dll").c_str()) == 0,
          "msimg32_orig.dll 来自同一目录");

    const Range proxy_range = ImageRange(proxy);
    for (const char* name : kExportNames) {
        FARPROC fn = proxy ? GetProcAddress(proxy, name) : nullptr;
        char line[160];
        snprintf(line, sizeof(line), "导出 %-14s -> %p, 位于我们的 msimg32.dll 内 [%p..%p)", name,
                 reinterpret_cast<void*>(fn), reinterpret_cast<void*>(proxy_range.begin),
                 reinterpret_cast<void*>(proxy_range.end));
        Check(fn && proxy_range.Contains(reinterpret_cast<uintptr_t>(fn)), line);
    }
    {
        HMODULE by_name = GetModuleHandleW(L"msimg32.dll");
        Check(by_name == proxy, "GetModuleHandleW(\"msimg32.dll\") 返回同一个模块");
    }

    Check(CallSetDdrawFlag(), "vSetDdrawflag() 转发调用不崩溃");
    const bool blend_ok = CallBlend();
    printf("     AlphaBlend(NULL, ...) 返回 %d\n", g_blend);
    Check(blend_ok, "AlphaBlend(NULL, ...) 转发调用不崩溃");
    Check(blend_ok && g_blend == FALSE, "AlphaBlend(NULL, ...) 返回真实 API 的 FALSE");

    // --- 宿主 ---------------------------------------------------------------
    const std::wstring dll = app_dir + L"\\BambuStudio.dll";
    HMODULE bs = LoadLibraryExW(dll.c_str(), nullptr, 0);
    if (!bs) {
        printf("LoadLibraryExW 调用失败: %lu\n", GetLastError());
        return 2;
    }
    printf("LoadLibraryExW(BambuStudio.dll) 返回 %p\n", static_cast<void*>(bs));

    // 宿主的导入表就是证据: 它必须指向我们的转发器,
    // 而不是真实的 msimg32_orig.dll 函数.
    {
        const std::vector<std::string> imports = ImportNames(bs, "MSIMG32.dll");
        printf("     BambuStudio.dll 从 MSIMG32.dll 导入: %zu [", imports.size());
        for (const std::string& n : imports) printf("%s ", n.c_str());
        printf("]\n");
        Check(Has(imports, "AlphaBlend") && Has(imports, "GradientFill"),
              "BambuStudio.dll 保留其 MSIMG32!AlphaBlend + MSIMG32!GradientFill 导入");

        void** slot = FindImportSlot(bs, "MSIMG32.dll", "AlphaBlend");
        const FARPROC orig_fn = orig ? GetProcAddress(orig, "AlphaBlend") : nullptr;
        if (slot && orig_fn) {
            const uintptr_t target = reinterpret_cast<uintptr_t>(*slot);
            printf("     IAT[MSIMG32!AlphaBlend] = %p, msimg32_orig!AlphaBlend = %p\n",
                   reinterpret_cast<void*>(target), reinterpret_cast<void*>(orig_fn));
            Check(proxy_range.Contains(target),
                  "BambuStudio.dll 的 MSIMG32!AlphaBlend 导入解析到我们的代理内部");
            Check(target != reinterpret_cast<uintptr_t>(orig_fn),
                  "宿主导入的是转发器, 而不是原始函数");
        } else {
            Check(false, "已找到 MSIMG32!AlphaBlend 导入槽位和原始导出");
        }
    }

    printf("等待 8 秒让代理线程运行 ...\n");
    Sleep(8000);

    HMODULE again = GetModuleHandleW(L"BambuStudio.dll");
    Check(again == bs, "GetModuleHandleW(L\"BambuStudio.dll\") 返回该模块");

    void** gpa = FindImportSlot(bs, "KERNEL32.dll", "GetProcAddress");
    if (gpa) {
        const void* current = *gpa;
        const void* kernel = reinterpret_cast<const void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"),
                                                                          "GetProcAddress"));
        printf("     IAT[KERNEL32!GetProcAddress] = %p, kernel32 导出 = %p\n", current, kernel);
        Check(current != kernel, "IAT 钩子已安装 (槽位不再指向 kernel32)");
    } else {
        Check(false, "已找到 KERNEL32!GetProcAddress 导入槽位");
    }

    const std::wstring log = LogPath(self_dir);
    Check(!log.empty(), "日志文件已在代理目录中创建");
    if (!log.empty()) {
        const std::string content = ReadLog(log, 16384);
        printf("     日志=%ls (%zu 字节)\n", log.c_str(), content.size());
        Check(!content.empty(), "日志文件非空");
        Check(content.find("proxy loaded: msimg32.dll") != std::string::npos,
              "日志写明了代理模块");
        Check(content.find("iat: hooked KERNEL32!GetProcAddress") != std::string::npos,
              "日志记录了 IAT 钩子");
        Check(content.find("forward: loaded msimg32_orig.dll") != std::string::npos,
              "日志记录了转发的模块加载");
        Check(content.find("config: auto_retry=") != std::string::npos, "日志记录了自动重试配置");
        printf("\n--- %ls ---\n%s\n---\n", log.c_str(), content.c_str());
    }

    printf("\n%s (%d 个失败)\n", g_failures ? "RESULT: FAILED" : "RESULT: PASSED", g_failures);
    ExitProcess(g_failures ? 1 : 0);
}
