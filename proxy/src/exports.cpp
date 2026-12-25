// 重新导出 msimg32.dll 的五个函数, 并将它们转发到 msimg32_orig.dll,
// 后者是位于本模块同目录下且与 System32\msimg32.dll 字节完全一致的副本.
//
// 为什么本模块可以作为代理: BambuStudio.dll 静态导入 MSIMG32.dll, 而 loader
// 在映射 host 映像时解析该导入 - 此时应用程序目录已经放入搜索顺序. 同样的
// 方法对 version.dll 无效: 当 BambuStudio.dll 加载时, version.dll 已经从
// System32 映射, loader 会复用已加载的同名模块, 而不会在 host 旁边查找.
//
// 原版 DLL 在 DllMain(PROCESS_ATTACH) 中加载, 早于 host 的 DllMain 调用任何
// 转发导出. loader lock 对每个线程是可重入的, 因此嵌套的 LoadLibraryExW 是
// 合法的; 触发本次加载的正是 host 自身对 MSIMG32.dll 的导入, 所以那一刻不会
// 有其他线程位于同一模块的 loader 中.

#include "exports.h"

#include <string>

#include "common.h"
#include "log.h"

extern "C" void* g_exports[Exports::kCount] = {};

// 失败软着陆目标: 一个返回 0 的普通函数. 从 thunk 跳转到它不会改动调用者的
// 栈和参数寄存器, 因此转发调用会退化为 "API 失败", 而不会崩溃.
extern "C" void* bs_export_stub() {
    return nullptr;
}

namespace {

constexpr wchar_t kOrigName[] = L"msimg32_orig.dll";

// 顺序与 Exports::Slot 相同, 即 thunk 从 g_exports 读取的顺序.
const char* const kNames[Exports::kCount] = {"AlphaBlend", "DllInitialize", "GradientFill", "TransparentBlt",
                                             "vSetDdrawflag"};

HMODULE g_orig = nullptr;
bool g_attempted = false;

void FillSlots(void* target) {
    for (size_t i = 0; i < Exports::kCount; ++i) g_exports[i] = target;
}

bool Bind() {
    wchar_t self[MAX_PATH];
    const DWORD self_len = GetModuleFileNameW(bspatch::Instance(), self, static_cast<DWORD>(_countof(self)));
    if (self_len == 0) {
        Log::Write("forward: cannot determine the proxy path (%lu), msimg32 exports return 0", GetLastError());
        return false;
    }
    if (self_len >= _countof(self)) {
        Log::Write("forward: proxy path is longer than MAX_PATH, msimg32 exports return 0");
        return false;
    }
    const std::wstring path = bspatch::ParentDir(std::wstring(self, self_len)) + L"\\" + kOrigName;

    const HMODULE module = LoadLibraryExW(path.c_str(), nullptr,
                                          LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) {
        Log::Write("forward: cannot load %s (error %lu), msimg32 exports return 0 until the process restarts",
                   bspatch::Utf8(path).c_str(), GetLastError());
        return false;
    }

    int bound = 0;
    for (size_t i = 0; i < Exports::kCount; ++i) {
        FARPROC fn = GetProcAddress(module, kNames[i]);
        if (!fn) {
            Log::Write("forward: %s is missing export %s", bspatch::Utf8(kOrigName).c_str(), kNames[i]);
            continue;
        }
        g_exports[i] = reinterpret_cast<void*>(fn);
        ++bound;
    }
    g_orig = module;
    Log::Write("forward: loaded msimg32_orig.dll at %s, %d/%d exports bound", bspatch::Utf8(path).c_str(), bound,
               static_cast<int>(Exports::kCount));
    return bound == static_cast<int>(Exports::kCount);
}

}  // namespace

namespace Exports {

bool Load() {
    if (g_orig) return true;
    if (g_attempted) return false;
    g_attempted = true;
    // 先填入 stub: 在 Bind() 仍在运行时调用导出 (例如 msimg32_orig 加载过程中
    // gdi32 请求 vSetDdrawflag) 会得到明确的 "不可用" 答复, 而不是空指针跳转.
    FillSlots(reinterpret_cast<void*>(&bs_export_stub));
    return Bind();
}

}  // namespace Exports
