// 在没有插件 agent 的情况下驱动入站回调包装函数: "真正"的注册函数是本地桩,
// 因此可以直接检查插件侧会保存的内容. 覆盖注销 (空 std::function) 路径
// 以及两次连续注册之间的隔离.

#include <windows.h>

#include <cstdio>
#include <functional>
#include <string>

#include "common.h"
#include "hooks.h"
#include "log.h"

namespace {

typedef std::function<void(std::string dev_id, std::string msg)> OnMessageFn;
typedef int (*TakeRawFn)(void*, void*);

int g_failures = 0;
int g_real_calls = 0;
int g_host_calls = 0;
int g_host2_calls = 0;
bool g_last_empty = false;
std::string g_last_dev = "dev-1";
void* g_last_ptr = nullptr;
OnMessageFn g_stored;  // 插件侧会保存的内容

void Check(bool ok, const char* what) {
    printf("[%s] %s\n", ok ? "  OK" : "FAIL", what);
    if (!ok) ++g_failures;
}

extern "C" int FakeRegister(void* agent, void* fn_raw) {
    (void)agent;
    ++g_real_calls;
    g_last_ptr = fn_raw;
    auto* fn = static_cast<OnMessageFn*>(fn_raw);
    if (!fn) {
        g_last_empty = true;
        return 0;
    }
    g_last_empty = !*fn;
    if (*fn) {
        g_stored = *fn;
        (*fn)(g_last_dev, "{\"command\":\"push_status\",\"gcode_state\":\"IDLE\"}");
    }
    return 0;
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

}  // namespace

int main() {
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring log_dir = std::wstring(tmp) + L"bspatch-hooks-test";
    if (!Log::Init(log_dir)) {
        printf("[FAIL] Log::Init 拒绝 %ls\n", log_dir.c_str());
        return 1;
    }
    bspatch::g_cfg.log_inbound = true;
    bspatch::g_cfg.wrap_inbound = true;

    FARPROC wrapper = Hooks::WrapName("bambu_network_set_on_local_message_fn",
                                      reinterpret_cast<FARPROC>(&FakeRegister));
    Check(wrapper && wrapper != reinterpret_cast<FARPROC>(&FakeRegister),
          "set_on_local_message_fn 解析到代理包装函数");

    const auto call = reinterpret_cast<TakeRawFn>(wrapper);
    OnMessageFn host = [](std::string dev, std::string) {
        ++g_host_calls;
        g_last_dev = dev;
    };

    const int rc = call(reinterpret_cast<void*>(0x1234), &host);
    Check(rc == 0, "注册调用返回原始返回码");
    Check(g_real_calls == 1 && !g_last_empty, "插件侧收到非空的 std::function");
    Check(g_host_calls == 1 && g_last_dev == "dev-1", "宿主回调收到了投递的消息");

    OnMessageFn empty;
    g_last_empty = false;
    const int rc2 = call(reinterpret_cast<void*>(0x1234), &empty);
    Check(rc2 == 0 && g_last_empty, "空的 std::function 以空形式透传 (注销)");

    // 第一次注册保留它自己的宿主回调: 重新注册不得让已保存的包装函数
    // 把消息投递给第二个 (空的) 回调.
    g_host_calls = 0;
    if (g_stored) g_stored("dev-1", "{\"command\":\"push_status\"}");
    Check(g_host_calls == 1, "之前的包装函数仍能到达它自己的宿主回调");

    // 即使关闭记录, 自动重试也需要入站包装函数; 当两个功能都关闭时,
    // 必须保持宿主回调原样不动.
    bspatch::g_cfg.log_inbound = false;
    bspatch::g_cfg.wrap_inbound = false;
    bspatch::g_cfg.auto_retry = true;
    g_last_dev = "dev-2";
    g_real_calls = 0;
    g_last_ptr = nullptr;
    OnMessageFn host2 = [](std::string, std::string) { ++g_host2_calls; };
    const int rc3 = call(reinterpret_cast<void*>(0x1234), &host2);
    Check(rc3 == 0 && g_real_calls == 1 && g_last_ptr != &host2,
          "仅开启 auto_retry (关闭记录) 仍会安装包装函数");
    Check(g_host2_calls == 1, "包装函数仍会向宿主回调投递消息");

    bspatch::g_cfg.auto_retry = false;
    g_real_calls = 0;
    g_last_ptr = nullptr;
    const int rc4 = call(reinterpret_cast<void*>(0x1234), &host2);
    Check(rc4 == 0 && g_real_calls == 1 && g_last_ptr == &host2,
          "关闭记录且关闭 auto_retry 时直接透传原始回调");

    Log::Flush();
    const std::wstring path = log_dir + L"\\bs_patch_" + std::to_wstring(GetCurrentProcessId()) + L".log";
    const std::string log = ReadText(path);
    DeleteFileW(path.c_str());
    Check(log.find("inbound: unregister (empty std::function)") != std::string::npos,
          "日志记录了注销操作");
    Check(log.find("inbound-local dev=dev-1") != std::string::npos, "日志记录了投递的消息");
    Check(log.find("inbound-local dev=dev-2") == std::string::npos,
          "log_inbound=0 时不为 auto_retry 包装的情况写 inbound 日志行");

    Log::Shutdown();
    printf("RESULT: %s (%d 个失败)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}
