#include <windows.h>

#include "common.h"
#include "exports.h"
#include "hooks.h"
#include "log.h"
#include "retry.h"

namespace {

// 由 DllMain(DLL_PROCESS_DETACH) 设置: worker 必须在其读取的 host 映像被
// 解除映射之前停止.
volatile LONG g_stop = 0;

bool Stopped() {
    return InterlockedCompareExchange(&g_stop, 0, 0) != 0;
}

DWORD WINAPI WorkerBody(void*) {
    wchar_t self_path[MAX_PATH];
    const DWORD self_len =
        GetModuleFileNameW(bspatch::Instance(), self_path, static_cast<DWORD>(_countof(self_path)));
    if (self_len == 0) return 0;
    const std::wstring self_dir = bspatch::ParentDir(std::wstring(self_path, self_len));

    bspatch::g_cfg = bspatch::LoadConfig(self_dir);
    if (!bspatch::HostAllowed(bspatch::g_cfg)) return 0;
    if (!Log::Init(bspatch::g_cfg.log_dir)) return 0;

    wchar_t exe_path[MAX_PATH];
    const DWORD exe_len = GetModuleFileNameW(nullptr, exe_path, static_cast<DWORD>(_countof(exe_path)));
    Log::Write("proxy loaded: msimg32.dll exe=%s pid=%lu dir=%s",
               bspatch::Utf8(bspatch::BaseName(std::wstring(exe_path, exe_len))).c_str(), GetCurrentProcessId(),
               bspatch::Utf8(self_dir).c_str());
    Log::Write("config: log_inbound=%d wrap_inbound=%d log_outbound=%d log_dir=%s", bspatch::g_cfg.log_inbound,
               bspatch::g_cfg.wrap_inbound, bspatch::g_cfg.log_outbound, bspatch::Utf8(bspatch::g_cfg.log_dir).c_str());
    Log::Write("config: auto_retry=%d retry_max=%d retry_delay_ms=%d retry_window_ms=%d retry_prepare_timeout_ms=%d",
               bspatch::g_cfg.auto_retry, bspatch::g_cfg.retry_max, bspatch::g_cfg.retry_delay_ms,
               bspatch::g_cfg.retry_window_ms, bspatch::g_cfg.retry_prepare_timeout_ms);
    Log::Write("config: fast_retry=%d fast_retry_ack_ms=%d notify=%d notify_duration_ms=%d", bspatch::g_cfg.fast_retry,
               bspatch::g_cfg.fast_retry_ack_ms, bspatch::g_cfg.notify, bspatch::g_cfg.notify_duration_ms);

    // 本模块作为 BambuStudio.dll 的依赖被加载时, GetModuleHandleW 会阻塞在
    // loader lock 上, 因此只有映像完成映射后它才会返回.
    HMODULE host = nullptr;
    const uint64_t deadline = Log::NowMs() + 60000;
    while (Log::NowMs() < deadline && !Stopped()) {
        host = GetModuleHandleW(L"BambuStudio.dll");
        if (host) break;
        Sleep(10);
    }
    if (!host) {
        Log::Write("BambuStudio.dll not loaded after 60s, worker exits");
        return 0;
    }
    Log::Write("BambuStudio.dll base=%p", reinterpret_cast<void*>(host));

    if (!Hooks::Install(host)) Log::Write("iat hook not installed, plugin calls stay invisible");
    // 在需要本模块之后, loader 可能仍会写入导入表; 稳定后再检查一次可以
    // 捕获被覆盖的槽位.
    Sleep(500);
    Hooks::WatchdogTick();

    while (!Stopped()) {
        Sleep(200);
        if (Stopped()) return 0;
        Hooks::WatchdogTick();
        // Retry 自行维护状态 (函数内静态变量), 因此除了这次 tick 之外没有
        // 其他启动步骤.
        Retry::Tick();
    }
    return 0;
}

DWORD WINAPI Worker(void* param) {
    try {
        return WorkerBody(param);
    } catch (...) {
        // 异常逃逸会终止 host 进程.
        Log::Write("worker: unexpected exception, thread stops");
        return 0;
    }
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        bspatch::SetInstance(instance);
        DisableThreadLibraryCalls(instance);
        // 现在就解析 msimg32_orig.dll: host 可能在其自身的 DllMain 中调用
        // 转发导出, 即在下方的 worker 开始运行之前. 失败只会影响转发调用
        // (它们返回 0), 绝不会影响 host 加载.
        Exports::Load();
        HANDLE thread = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
    } else if (reason == DLL_PROCESS_DETACH) {
        // 这里不能等待也不能写日志: 进程可能正在退出.
        InterlockedExchange(&g_stop, 1);
    }
    return TRUE;
}
