#include "hooks.h"

#include <cstring>
#include <functional>
#include <memory>
#include <new>

#include "common.h"
#include "log.h"
#include "pe_image.h"
#include "print_params.h"
#include "retry.h"

namespace {

// 打印入口的原始导出地址; 包装函数先保存参数, 再经这些地址调用插件.
void* g_orig_start_local_print = nullptr;
void* g_orig_start_local_print_with_record = nullptr;
void* g_orig_start_print = nullptr;
void* g_orig_destroy_agent = nullptr;

typedef std::function<void(std::string dev_id, std::string msg)> OnMessageFn;

typedef FARPROC(WINAPI* GetProcAddressFn)(HMODULE, LPCSTR);
typedef int (*SendMsgToPrinterFn)(void*, std::string, std::string, int, int);
typedef int (*SetCallbackRawFn)(void*, void*);
typedef int (*DestroyAgentFn)(void*);
typedef int (*SetCallbackTypedFn)(void*, OnMessageFn);
typedef bool (*IsServerConnectedFn)(void*);

GetProcAddressFn g_real_gpa = nullptr;
void** g_gpa_slot = nullptr;
// 一旦槽位中既不是我们的钩子也不是原始值就设置: 该槽位现在归其他组件所有,
// 代理将停止改写它.
volatile LONG g_hook_dropped = 0;

// 原始插件入口点, 在 host 解析它们时填充.
void* g_orig_set_local_msg = nullptr;
void* g_orig_set_cloud_msg = nullptr;
void* g_orig_send_to_printer = nullptr;
void* g_orig_send_message = nullptr;
void* g_orig_is_server_connected = nullptr;

// 入站状态. 每次注册都拥有自己捕获的回调, 由插件保存的包装 lambda 持有,
// 因此被替换的注册绝不会把消息投递给之前的 host 回调.
volatile LONG g_inbound_off = 0;
volatile LONG g_server_connected = 0;
volatile LONG g_stall_reported = 0;
volatile uint64_t g_local_registered_at = 0;
volatile uint64_t g_last_local_msg_at = 0;

constexpr uint32_t kStallMs = 45000;

uint64_t Hash64(const char* data, size_t len) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint8_t>(data[i]);
        h *= 1099511628211ull;
    }
    return h;
}

// push_status 每秒到达多次, 且其顶层总是包含 "print" 键, 若把普通字段视为
// 关注对象就会记录所有内容. 只有会改变状态的字段才无条件记录; 其他内容按
// 设备采样.
bool StateChanging(const std::string& json) {
    static const char* const kKeys[] = {"\"command\"",   "\"result\"",       "\"gcode_state\"",
                                       "\"print_error\"", "\"mc_print_error\"", "\"upgrade_state\"",
                                       "\"hms\"",         "\"ams_status\""};
    for (const char* key : kKeys)
        if (json.find(key) != std::string::npos) return true;
    return false;
}

void LogMessage(const char* channel, const std::string& dev, const std::string& msg) {
    std::string key = dev;
    key += '|';
    key += msg.substr(0, 512);

    if (StateChanging(msg)) {
        const std::string category = std::string("inbound-") + channel;
        if (!Log::Seen(category.c_str(), Hash64(key.data(), key.size()), 1000)) return;
        Log::Write("inbound-%s dev=%s len=%zu %s", channel, dev.c_str(), msg.size(),
                   bspatch::Trunc(msg, 4096).c_str());
        return;
    }
    const std::string category = std::string("inbound-") + channel + "-rate";
    if (!Log::Seen(category.c_str(), Hash64(dev.data(), dev.size()), 2000)) return;
    Log::Write("[rate-limited] inbound-%s dev=%s len=%zu %s", channel, dev.c_str(), msg.size(),
               bspatch::Trunc(msg, 4096).c_str());
}

// 复制在另一个模块中创建的 std::function 绝不能导致进程崩溃: 复制操作位于
// 独立函数中, 使 __try 保持合法 (该栈帧中没有可展开对象).
int CopyMessageFn(void* src, void* dst) {
    new (dst) OnMessageFn(*static_cast<OnMessageFn*>(src));
    return 0;
}

extern "C" int CopyMessageFnGuarded(void* src, void* dst) {
    __try {
        return CopyMessageFn(src, dst);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void DestroyMessageFn(OnMessageFn* fn) {
    fn->~OnMessageFn();
    free(fn);
}

// 副本位于堆上, 以便 shared_ptr 用一个析构函数持有它, 即使插件释放最后一个
// 引用时该析构函数也仍会运行.
std::shared_ptr<OnMessageFn> CaptureMessageFn(void* src) {
    void* mem = malloc(sizeof(OnMessageFn));
    if (!mem) return nullptr;
    bool ok = false;
    try {
        ok = CopyMessageFnGuarded(src, mem) == 0;
    } catch (...) {
        ok = false;
    }
    if (!ok) {
        free(mem);
        return nullptr;
    }
    return std::shared_ptr<OnMessageFn>(static_cast<OnMessageFn*>(mem), DestroyMessageFn);
}

void InvokeHost(OnMessageFn* fn, const std::string& dev, const std::string& msg) {
    try {
        (*fn)(dev, msg);
    } catch (...) {
        Log::Write("WARN: host message callback threw, message dropped");
    }
}

// 记录功能只是日志开关: 关闭时自动重试仍可工作, 因此包装函数在运行时而不是
// 注册时询问该状态.
bool Recording() { return bspatch::g_cfg.log_inbound && bspatch::g_cfg.wrap_inbound; }

void OnLocalMessage(const std::shared_ptr<OnMessageFn>& host, void* agent, std::string dev, std::string msg) {
    g_last_local_msg_at = Log::NowMs();
    InterlockedExchange(&g_stall_reported, 0);
    // 自动重试自行监视流量: 记录开关 (log_inbound / log_outbound) 只决定
    // 写入日志的内容, 绝不决定功能是否工作.
    try {
        Retry::OnInbound(agent, "local", dev, msg);
    } catch (...) {
    }
    if (Recording() && !InterlockedCompareExchange(&g_inbound_off, 0, 0)) {
        try {
            LogMessage("local", dev, msg);
        } catch (...) {
        }
    }
    if (host && *host) InvokeHost(host.get(), dev, msg);
}

void OnCloudMessage(const std::shared_ptr<OnMessageFn>& host, void* agent, std::string dev, std::string msg) {
    try {
        Retry::OnInbound(agent, "cloud", dev, msg);
    } catch (...) {
    }
    if (Recording() && !InterlockedCompareExchange(&g_inbound_off, 0, 0)) {
        try {
            LogMessage("cloud", dev, msg);
        } catch (...) {
        }
    }
    if (host && *host) InvokeHost(host.get(), dev, msg);
}

// 只有当捕获成功且记录或自动重试需要时才包装注册; 否则原样传递原始参数
// 指针. 空的 std::function 表示 "取消注册", 因此会作为空对象转发.
int W_set_local_message(void* agent, void* fn_raw) {
    Log::Write("inbound: set_on_local_message_fn agent=%p fn=%p", agent, fn_raw);
    auto raw = reinterpret_cast<SetCallbackRawFn>(g_orig_set_local_msg);
    if (!raw) return -1;
    // 包装函数同时承载自动重试和消息记录, 只要其中任一功能需要就会安装.
    if (!Recording() && !bspatch::g_cfg.auto_retry) return raw(agent, fn_raw);
    if (g_inbound_off || !fn_raw) return raw(agent, fn_raw);

    std::shared_ptr<OnMessageFn> host = CaptureMessageFn(fn_raw);
    if (!host) {
        InterlockedExchange(&g_inbound_off, 1);
        Log::Write("WARN: inbound callback capture failed, inbound logging disabled");
        return raw(agent, fn_raw);
    }
    if (!*host) {
        Log::Write("inbound: unregister (empty std::function)");
        g_local_registered_at = 0;
        return raw(agent, host.get());
    }

    OnMessageFn mine;
    try {
        mine = [host, agent](std::string dev, std::string msg) { OnLocalMessage(host, agent, dev, msg); };
    } catch (...) {
        Log::Write("WARN: cannot build the inbound wrapper, registering the raw callback");
        return raw(agent, fn_raw);
    }
    const int rc = reinterpret_cast<SetCallbackTypedFn>(g_orig_set_local_msg)(agent, mine);
    if (rc == 0) {
        g_local_registered_at = Log::NowMs();
        g_last_local_msg_at = g_local_registered_at;
        InterlockedExchange(&g_stall_reported, 0);
    } else {
        Log::Write("inbound: set_on_local_message_fn registration failed, rc=%d", rc);
    }
    return rc;
}

int W_set_cloud_message(void* agent, void* fn_raw) {
    Log::Write("inbound: set_on_message_fn agent=%p fn=%p", agent, fn_raw);
    auto raw = reinterpret_cast<SetCallbackRawFn>(g_orig_set_cloud_msg);
    if (!raw) return -1;
    if (!Recording() && !bspatch::g_cfg.auto_retry) return raw(agent, fn_raw);
    if (g_inbound_off || !fn_raw) return raw(agent, fn_raw);

    std::shared_ptr<OnMessageFn> host = CaptureMessageFn(fn_raw);
    if (!host) {
        InterlockedExchange(&g_inbound_off, 1);
        Log::Write("WARN: inbound callback capture failed, inbound logging disabled");
        return raw(agent, fn_raw);
    }
    if (!*host) {
        Log::Write("inbound: unregister (empty std::function)");
        return raw(agent, host.get());
    }

    OnMessageFn mine;
    try {
        mine = [host, agent](std::string dev, std::string msg) { OnCloudMessage(host, agent, dev, msg); };
    } catch (...) {
        Log::Write("WARN: cannot build the inbound wrapper, registering the raw callback");
        return raw(agent, fn_raw);
    }
    const int rc = reinterpret_cast<SetCallbackTypedFn>(g_orig_set_cloud_msg)(agent, mine);
    if (rc != 0) Log::Write("inbound: set_on_message_fn registration failed, rc=%d", rc);
    return rc;
}

// 云端和局域网的命令路径签名相同, 因此两个包装函数共用此实现.
// 无论 log_outbound 如何设置都会调用 Retry::OnOutbound: 记录开关控制的是
// 日志, 而不是功能.
int SendThrough(const char* what, const char* channel, void* orig, void* agent, const std::string& dev_id,
                const std::string& json, int qos, int flag) {
    auto real = reinterpret_cast<SendMsgToPrinterFn>(orig);
    try {
        Retry::OnOutbound(agent, channel, dev_id, json, qos, flag);
    } catch (...) {
    }
    if (!real) return -1;
    if (!bspatch::g_cfg.log_outbound) return real(agent, dev_id, json, qos, flag);
    // 日志记录发生在调用之前, 绝不能向插件抛出异常.
    try {
        Log::Write("outbound: %s agent=%p dev=%s qos=%d flag=%d len=%zu %s", what, agent, dev_id.c_str(), qos, flag,
                   json.size(), bspatch::Trunc(json, 4096).c_str());
    } catch (...) {
    }
    const int rc = real(agent, dev_id, json, qos, flag);
    try {
        Log::Write("outbound: %s dev=%s ret=%d", what, dev_id.c_str(), rc);
    } catch (...) {
    }
    return rc;
}

int W_send_to_printer(void* agent, std::string dev_id, std::string json, int qos, int flag) {
    return SendThrough("send_message_to_printer", "local", g_orig_send_to_printer, agent, dev_id, json, qos, flag);
}

// 云端路径 (MachineObject::cloud_publish_json): 插件也在这里发送
// project_file, 因此同样适用自动重试观察逻辑.
int W_send_message(void* agent, std::string dev_id, std::string json, int qos, int flag) {
    return SendThrough("send_message", "cloud", g_orig_send_message, agent, dev_id, json, qos, flag);
}

// 插件销毁 agent 前作废挂起的自动重试: 否则 worker 可能在 agent 释放后仍
// 调用 start_* (退出程序时的偶发崩溃点).
int W_destroy_agent(void* agent) {
    try {
        Retry::OnAgentDestroyed(agent);
    } catch (...) {
    }
    auto real = reinterpret_cast<DestroyAgentFn>(g_orig_destroy_agent);
    if (!real) return -1;
    return real(agent);
}

// 记录插件打印入口的返回码 (仅日志, 不改变行为).
void LogStartReturn(const char* name, int rc) {
    if (!bspatch::g_cfg.log_outbound) return;
    try {
        Log::Write("plugin: %s ret=%d", name, rc);
    } catch (...) {
    }
}

// 插件打印入口按值接收 PrintParams 与若干 std::function: 与插件导出同签名
// 的 C++ 包装函数在 MSVC x64 ABI 下与原函数指针可互换, 因此无需汇编跳板.
int W_start_print(void* agent, bbl::PrintParams params, bbl::OnUpdateStatusFn update_fn,
                  bbl::WasCancelledFn cancel_fn, bbl::OnWaitFn wait_fn) {
    try {
        Retry::OnStartRequest(agent, "bambu_network_start_print", params);
    } catch (...) {
    }
    auto real = reinterpret_cast<Retry::StartPrintFn>(g_orig_start_print);
    if (!real) {
        Retry::OnStartResult(agent, "bambu_network_start_print", -1);
        return -1;
    }
    const int rc = real(agent, params, update_fn, cancel_fn, wait_fn);
    LogStartReturn("bambu_network_start_print", rc);
    Retry::OnStartResult(agent, "bambu_network_start_print", rc);
    return rc;
}

int W_start_local_print_with_record(void* agent, bbl::PrintParams params, bbl::OnUpdateStatusFn update_fn,
                                    bbl::WasCancelledFn cancel_fn, bbl::OnWaitFn wait_fn) {
    try {
        Retry::OnStartRequest(agent, "bambu_network_start_local_print_with_record", params);
    } catch (...) {
    }
    auto real = reinterpret_cast<Retry::StartPrintFn>(g_orig_start_local_print_with_record);
    if (!real) {
        Retry::OnStartResult(agent, "bambu_network_start_local_print_with_record", -1);
        return -1;
    }
    const int rc = real(agent, params, update_fn, cancel_fn, wait_fn);
    LogStartReturn("bambu_network_start_local_print_with_record", rc);
    Retry::OnStartResult(agent, "bambu_network_start_local_print_with_record", rc);
    return rc;
}

int W_start_local_print(void* agent, bbl::PrintParams params, bbl::OnUpdateStatusFn update_fn,
                        bbl::WasCancelledFn cancel_fn) {
    try {
        Retry::OnStartRequest(agent, "bambu_network_start_local_print", params);
    } catch (...) {
    }
    auto real = reinterpret_cast<Retry::StartLocalPrintFn>(g_orig_start_local_print);
    if (!real) {
        Retry::OnStartResult(agent, "bambu_network_start_local_print", -1);
        return -1;
    }
    const int rc = real(agent, params, update_fn, cancel_fn);
    LogStartReturn("bambu_network_start_local_print", rc);
    Retry::OnStartResult(agent, "bambu_network_start_local_print", rc);
    return rc;
}

bool W_is_server_connected(void* agent) {
    auto real = reinterpret_cast<IsServerConnectedFn>(g_orig_is_server_connected);
    const bool connected = real ? real(agent) : false;
    if (connected) {
        if (InterlockedExchange(&g_server_connected, 1) == 0)
            Log::Write("state: is_server_connected -> true");
    } else {
        InterlockedExchange(&g_server_connected, 0);
    }
    return connected;
}

std::string ModuleName(HMODULE module) {
    wchar_t buf[MAX_PATH];
    const DWORD n = GetModuleFileNameW(module, buf, static_cast<DWORD>(_countof(buf)));
    if (n == 0) return "?";
    return bspatch::Utf8(std::wstring(buf, n));
}

struct HookEntry {
    const char* name;
    void* wrapper;
    void** orig;
};

const HookEntry kEntries[] = {
    {"bambu_network_set_on_local_message_fn", reinterpret_cast<void*>(&W_set_local_message), &g_orig_set_local_msg},
    {"bambu_network_set_on_message_fn", reinterpret_cast<void*>(&W_set_cloud_message), &g_orig_set_cloud_msg},
    {"bambu_network_send_message_to_printer", reinterpret_cast<void*>(&W_send_to_printer), &g_orig_send_to_printer},
    {"bambu_network_send_message", reinterpret_cast<void*>(&W_send_message), &g_orig_send_message},
    {"bambu_network_is_server_connected", reinterpret_cast<void*>(&W_is_server_connected),
     &g_orig_is_server_connected},
    {"bambu_network_start_local_print", reinterpret_cast<void*>(&W_start_local_print), &g_orig_start_local_print},
    {"bambu_network_start_local_print_with_record",
     reinterpret_cast<void*>(&W_start_local_print_with_record), &g_orig_start_local_print_with_record},
    {"bambu_network_start_print", reinterpret_cast<void*>(&W_start_print), &g_orig_start_print},
    {"bambu_network_destroy_agent", reinterpret_cast<void*>(&W_destroy_agent), &g_orig_destroy_agent},
};

FARPROC WINAPI HookGetProcAddress(HMODULE module, LPCSTR name) {
    FARPROC fn = g_real_gpa ? g_real_gpa(module, name) : nullptr;
    // 序号查找通过 LPCSTR 传递整数; 解引用会导致访问异常.
    if (!name || IS_INTRESOURCE(name)) return fn;
    if (strncmp(name, "bambu_network_", 14) != 0) return fn;
    return Hooks::WrapName(name, fn, module);
}

// loader 在解析导入时会改写槽位; 如果槽位中既不是我们的钩子也不是原始指针,
// 则说明它属于其他组件, 此后将不再触碰.
void ReArm() {
    if (!g_gpa_slot || g_hook_dropped) return;
    void* current = *g_gpa_slot;
    if (current == reinterpret_cast<void*>(&HookGetProcAddress)) return;
    if (current != reinterpret_cast<void*>(g_real_gpa)) {
        InterlockedExchange(&g_hook_dropped, 1);
        Log::Write("iat: slot changed by another component, hook dropped");
        return;
    }
    DWORD old = 0;
    if (!VirtualProtect(g_gpa_slot, sizeof(void*), PAGE_READWRITE, &old)) {
        InterlockedExchange(&g_hook_dropped, 1);
        Log::Write("WARN: cannot make the IAT slot writable (%lu), hook dropped", GetLastError());
        return;
    }
    *g_gpa_slot = reinterpret_cast<void*>(&HookGetProcAddress);
    DWORD ignored = 0;
    if (!VirtualProtect(g_gpa_slot, sizeof(void*), old, &ignored)) {
        InterlockedExchange(&g_hook_dropped, 1);
        Log::Write("WARN: cannot restore IAT slot protection (%lu), further rewrites stopped", GetLastError());
        return;
    }
    Log::Write("iat: GetProcAddress slot was overwritten by the loader, hook re-armed");
}

}  // namespace

namespace Hooks {

FARPROC WrapName(const char* name, FARPROC fn, HMODULE module) {
    const HookEntry* hit = nullptr;
    for (const HookEntry& entry : kEntries)
        if (strcmp(entry.name, name) == 0) {
            hit = &entry;
            break;
        }
    if (!hit) {
        Log::Write("plugin: resolve %s -> %p (not wrapped)", name, reinterpret_cast<void*>(fn));
        return fn;
    }
    if (!fn) {
        Log::Write("plugin: resolve %s -> MISSING, module has no such export", name);
        return nullptr;
    }
    InterlockedExchangePointer(reinterpret_cast<PVOID volatile*>(hit->orig), reinterpret_cast<PVOID>(fn));
    // 重试必须通过原始导出发出, 而不是通过包装函数: 若经包装函数调用, 捕获
    // 的请求会被覆盖, 返回码也会被重复记录.
    try {
        if (strcmp(name, "bambu_network_start_print") == 0 ||
            strcmp(name, "bambu_network_start_local_print") == 0 ||
            strcmp(name, "bambu_network_start_local_print_with_record") == 0)
            Retry::SetStartFunction(name, reinterpret_cast<void*>(fn));
        else if (strcmp(name, "bambu_network_send_message") == 0 ||
                 strcmp(name, "bambu_network_send_message_to_printer") == 0)
            Retry::SetSendFunction(name, reinterpret_cast<void*>(fn));
    } catch (...) {
    }
    if (module)
        Log::Write("plugin: resolve %s -> %p in %s, wrapper=%p", name, reinterpret_cast<void*>(fn),
                   ModuleName(module).c_str(), hit->wrapper);
    else
        Log::Write("plugin: resolve %s -> %p, wrapper=%p", name, reinterpret_cast<void*>(fn), hit->wrapper);
    return reinterpret_cast<FARPROC>(hit->wrapper);
}

bool Install(HMODULE target) {
    if (g_gpa_slot) return true;
    Pe::Image image;
    if (!image.Parse(reinterpret_cast<void*>(target))) {
        Log::Write("iat: cannot parse target image, hook not installed");
        return false;
    }
    void** slot = image.FindIatSlot("KERNEL32.dll", "GetProcAddress");
    if (!slot) {
        Log::Write("iat: KERNEL32!GetProcAddress not found in the target import table");
        return false;
    }
    g_real_gpa = reinterpret_cast<GetProcAddressFn>(*slot);
    if (!g_real_gpa) {
        Log::Write("iat: GetProcAddress slot is empty, hook not installed");
        return false;
    }
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
        Log::Write("iat: VirtualProtect failed (%lu), hook not installed", GetLastError());
        return false;
    }
    *slot = reinterpret_cast<void*>(&HookGetProcAddress);
    DWORD ignored = 0;
    if (!VirtualProtect(slot, sizeof(void*), old, &ignored)) {
        Log::Write("WARN: cannot restore IAT slot protection (%lu), further rewrites stopped", GetLastError());
        InterlockedExchange(&g_hook_dropped, 1);
    }
    g_gpa_slot = slot;
    Log::Write("iat: hooked KERNEL32!GetProcAddress at %p (original=%p, hook=%p)", slot,
               reinterpret_cast<void*>(g_real_gpa), reinterpret_cast<void*>(&HookGetProcAddress));
    return true;
}

void WatchdogTick() {
    ReArm();
    // 没有包装函数时就没有属于我们的回调可供观察.
    if (!bspatch::g_cfg.wrap_inbound) return;
    if (!g_local_registered_at) return;
    if (g_inbound_off || !InterlockedCompareExchange(&g_server_connected, 0, 0)) return;
    if (InterlockedCompareExchange(&g_stall_reported, 0, 0)) return;
    const uint64_t last = g_last_local_msg_at ? g_last_local_msg_at : g_local_registered_at;
    if (Log::NowMs() - last < kStallMs) return;
    InterlockedExchange(&g_stall_reported, 1);
    Log::Write("WARN inbound_stall 45s: no local message since set_on_local_message_fn while server connected");
}

}  // namespace Hooks
