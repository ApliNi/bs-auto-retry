// 用假时钟和假的插件打印入口驱动自动重试状态机, 因此无需打印机即可观察
// 每一个决策 (捕获请求, 布防, 跟踪, 调用原始导出, 放弃). 每个用例使用自己的
// 设备名与任务 id: 模块只跟踪一个任务.
//
// 这里重现真实世界的流程:
//   host 调用 start_print -> 插件登记任务
//   -> 打印机回显 project_file {"result":"success"} 并进入 PREPARE
//   -> 7..11 秒后 gcode_state IDLE, print_error=0
//   -> 没有任何可报告的信息, 任务就这样消失了.
// 此时代理应再次直接调用插件的 start_print, 由插件重新登记任务 (新 id).

#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

#include "common.h"
#include "log.h"
#include "notify.h"
#include "print_params.h"
#include "retry.h"

namespace {

int g_failures = 0;
int g_cloud_calls = 0;
int g_local_calls = 0;
int g_record_calls = 0;
int g_next_rc = 0;
uint64_t g_now = 1000;

struct Call {
    std::string kind;
    void* agent = nullptr;
    std::string dev_id;
    std::string filename;
    std::string ams_mapping;
};

std::vector<Call> g_calls;
std::string g_echo_new_id;      // 非空时, 假插件在调用期间发出该 id 的任务回显
void (*g_during_call)() = nullptr;  // 模拟宿主在插件调用进行期间发起的操作

struct SendCall {
    void* agent = nullptr;
    std::string dev_id;
    std::string json;
    int qos = -1;
    int flag = -1;
};

std::vector<SendCall> g_send_calls;
int g_cloud_send_calls = 0;
int g_local_send_calls = 0;
int g_send_rc = 0;
void (*g_during_send)() = nullptr;  // 模拟打印机在 send 调用期间推送状态

void RunDuringSend() {
    if (!g_during_send) return;
    void (*during)() = g_during_send;
    g_during_send = nullptr;
    during();
}

int FakeSendCloud(void* agent, std::string dev_id, std::string json, int qos, int flag) {
    ++g_cloud_send_calls;
    g_send_calls.push_back(SendCall{agent, dev_id, json, qos, flag});
    RunDuringSend();
    return g_send_rc;
}

int FakeSendLocal(void* agent, std::string dev_id, std::string json, int qos, int flag) {
    ++g_local_send_calls;
    g_send_calls.push_back(SendCall{agent, dev_id, json, qos, flag});
    RunDuringSend();
    return g_send_rc;
}

std::vector<std::string> g_notifications;

void TestSink(const std::string& utf8_text, int duration_ms) {
    (void)duration_ms;
    g_notifications.push_back(utf8_text);
}

void Check(bool ok, const char* what) {
    if (!ok) ++g_failures;
    printf("[%s] %s\n", ok ? "PASS" : "FAIL", what);
}

uint64_t FakeClock() { return g_now; }

void Record(const char* kind, void* agent, const bbl::PrintParams& params) {
    g_calls.push_back(Call{kind, agent, params.dev_id, params.filename, params.ams_mapping});
}

int FakeStartPrint(void* agent, bbl::PrintParams params, bbl::OnUpdateStatusFn update_fn,
                   bbl::WasCancelledFn cancel_fn, bbl::OnWaitFn wait_fn) {
    ++g_cloud_calls;
    Record("start_print", agent, params);
    // 代理必须传入可调用的回调, 插件会直接调用它们.
    if (update_fn) update_fn(0, 0, "ok");
    if (cancel_fn && cancel_fn()) return -999;
    if (wait_fn && !wait_fn(0, "{}")) return -998;
    if (g_during_call) {
        void (*during)() = g_during_call;
        g_during_call = nullptr;
        during();
    }
    if (!g_echo_new_id.empty()) {
        const std::string id = g_echo_new_id;
        g_echo_new_id.clear();
        std::string json = "{\"command\":\"project_file\",\"result\":\"success\",\"job_id\":\"" + id + "\"}";
        Retry::OnInbound(agent, "cloud", params.dev_id, json);
    }
    return g_next_rc;
}

int FakeStartLocalPrint(void* agent, bbl::PrintParams params, bbl::OnUpdateStatusFn update_fn,
                        bbl::WasCancelledFn cancel_fn) {
    ++g_local_calls;
    Record("start_local_print", agent, params);
    if (update_fn) update_fn(0, 0, "ok");
    if (cancel_fn && cancel_fn()) return -999;
    if (!g_echo_new_id.empty()) {
        const std::string id = g_echo_new_id;
        g_echo_new_id.clear();
        std::string json = "{\"message\":\"project_file\",\"result\":\"success\",\"job_id\":\"" + id + "\"}";
        Retry::OnInbound(agent, "local", params.dev_id, json);
    }
    return g_next_rc;
}

int FakeStartLocalRecord(void* agent, bbl::PrintParams params, bbl::OnUpdateStatusFn update_fn,
                         bbl::WasCancelledFn cancel_fn, bbl::OnWaitFn wait_fn) {
    ++g_record_calls;
    Record("start_local_print_with_record", agent, params);
    if (update_fn) update_fn(0, 0, "ok");
    if (cancel_fn && cancel_fn()) return -999;
    if (wait_fn && !wait_fn(0, "{}")) return -998;
    return g_next_rc;
}

// 打印机推送的状态结构 (所有字段都在 "print" 下).
std::string Status(const char* state, int print_error) {
    std::string json = "{\"print\":{\"command\":\"push_status\",\"gcode_state\":\"";
    json += state;
    json += "\",\"print_error\":";
    json += std::to_string(print_error);
    json += "}}";
    return json;
}

// 打印机的 project_file 回显.
std::string Echo(const char* job_id) {
    std::string json = "{\"command\":\"project_file\",\"result\":\"success\",\"reason\":\"\"";
    json += ",\"job_id\":\"";
    json += job_id;
    json += "\",\"subtask_id\":\"sub-1\",\"url\":\"ftp:///cache/3mf/a.3mf\","
            "\"param\":\"Metadata/plate_1.gcode\",\"ams_mapping\":[0]}";
    return json;
}

// 真实打印机回显的形态: 整个命令在 "print" 下, job_id 为数字.
std::string EchoNested(const char* job_id) {
    std::string json = "{\"print\":{\"command\":\"project_file\",\"job_id\":";
    json += job_id;
    json += ",\"subtask_id\":\"";
    json += job_id;
    json += "\",\"result\":\"success\",\"reason\":\"success\","
            "\"url\":\"ftp:///cache/3mf/a.3mf\",\"param\":\"Metadata/plate_1.gcode\"}}";
    return json;
}

bbl::PrintParams Params(const std::string& dev, const std::string& file) {
    bbl::PrintParams p{};
    p.dev_id = dev;
    p.filename = file;
    p.ams_mapping = "[0]";
    p.connection_type = "cloud";
    return p;
}

void ResetCalls() {
    g_calls.clear();
    g_cloud_calls = 0;
    g_local_calls = 0;
    g_record_calls = 0;
    g_next_rc = 0;
    g_echo_new_id.clear();
    g_during_call = nullptr;
    g_send_calls.clear();
    g_cloud_send_calls = 0;
    g_local_send_calls = 0;
    g_send_rc = 0;
    g_during_send = nullptr;
}

std::string ReadText(const std::wstring& path) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    std::string out;
    char buffer[8192];
    DWORD got = 0;
    while (ReadFile(file, buffer, sizeof(buffer), &got, nullptr) && got) out.append(buffer, got);
    CloseHandle(file);
    return out;
}

bool Contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

bool HasNotify(const char* needle) {
    for (const std::string& s : g_notifications)
        if (Contains(s, needle)) return true;
    return false;
}

int CountNotify(const char* needle) {
    int n = 0;
    for (const std::string& s : g_notifications)
        if (Contains(s, needle)) ++n;
    return n;
}

// 一次完整周期: PREPARE -> 7 秒 -> IDLE -> 延迟结束 -> Tick.
void SilentCancel(const char* dev) {
    Retry::OnInbound(nullptr, "cloud", dev, Status("PREPARE", 0));
    g_now += 7000;
    Retry::OnInbound(nullptr, "cloud", dev, Status("IDLE", 0));
    g_now += 3000;
}

}  // namespace

int main() {
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring log_dir = std::wstring(tmp) + L"bspatch-retry-test";
    if (!Log::Init(log_dir)) {
        printf("[FAIL] Log::Init 拒绝 %ls\n", log_dir.c_str());
        return 1;
    }
    bspatch::g_cfg.auto_retry = true;
    bspatch::g_cfg.retry_max = 3;
    bspatch::g_cfg.retry_delay_ms = 3000;
    bspatch::g_cfg.retry_window_ms = 60000;
    bspatch::g_cfg.retry_prepare_timeout_ms = 60000;
    // 先聚焦插件回退路径; 用例 32 起开启快速回放并注册 send 导出.
    bspatch::g_cfg.fast_retry = false;
    bspatch::g_cfg.fast_retry_ack_ms = 3000;
    bspatch::g_cfg.notify = true;
    bspatch::g_cfg.notify_duration_ms = 4000;
    // 自动重试必须在关闭记录时也能工作; 用例 1 就是在关闭记录的情况下运行的.
    bspatch::g_cfg.log_inbound = false;
    bspatch::g_cfg.log_outbound = false;

    Notify::SetTestSink(&TestSink);
    Retry::SetClockForTest(&FakeClock);
    Retry::SetStartFunction("bambu_network_start_print", reinterpret_cast<void*>(&FakeStartPrint));
    Retry::SetStartFunction("bambu_network_start_local_print", reinterpret_cast<void*>(&FakeStartLocalPrint));
    Retry::SetStartFunction("bambu_network_start_local_print_with_record",
                            reinterpret_cast<void*>(&FakeStartLocalRecord));
    // --- 1: 捕获宿主请求, 静默取消后调用一次 start_print ----------------
    {
        ResetCalls();
        const bbl::PrintParams p = Params("dev-A", "C:/tmp/a.3mf");
        Retry::OnStartRequest(reinterpret_cast<void*>(0x1111), "bambu_network_start_print", p);
        Retry::OnInbound(nullptr, "cloud", "dev-A", Echo("41000"));
        Retry::OnInbound(nullptr, "cloud", "dev-A", Status("PREPARE", 0));
        g_now += 7000;
        Retry::OnInbound(nullptr, "cloud", "dev-A", Status("IDLE", 0));
        Check(g_calls.empty(), "1: 延迟结束前不会重新下发");
        Retry::Tick();  // prepare 后 7 秒, 距离重试还有 3 秒
        Check(g_calls.empty(), "1: 在 retry_delay_ms 之前 tick 不会调用插件");
        g_now += 3000;
        g_echo_new_id = "41100";
        Retry::Tick();
        Check(g_cloud_calls == 1 && g_local_calls == 0 && g_record_calls == 0,
              "1: 恰好一次重新下发, 且经由 start_print");
        Check(g_calls.size() == 1 && g_calls[0].kind == "start_print", "1: 记录的类型是 start_print");
        Check(g_calls.size() == 1 && g_calls[0].agent == reinterpret_cast<void*>(0x1111),
              "1: 使用宿主原来的 agent");
        Check(g_calls.size() == 1 && g_calls[0].dev_id == "dev-A" && g_calls[0].filename == "C:/tmp/a.3mf" &&
                  g_calls[0].ams_mapping == "[0]",
              "1: 完整复用宿主传入的 PrintParams");
        // 假插件在调用期间发出了新任务 id 的回显: 必须保留尝试计数.
        Retry::Tick();
        Check(g_cloud_calls == 1, "1: 之后的 tick 不会再次重新下发");
        // 重复的 IDLE 报告 (每秒一次 push_status) 不得增加尝试次数.
        Retry::OnInbound(nullptr, "cloud", "dev-A", Status("IDLE", 0));
        g_now += 3000;
        Retry::Tick();
        Check(g_cloud_calls == 1, "1: 重复的 IDLE 报告不会触发第二次重新下发");
    }

    // --- 2: 已经开始运行的任务永不重试 ------------------------------------
    {
        ResetCalls();
        g_notifications.clear();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-B", "b.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-B", Echo("42000"));
        Retry::OnInbound(nullptr, "cloud", "dev-B", Status("PREPARE", 0));
        g_now += 4000;
        Retry::OnInbound(nullptr, "cloud", "dev-B", Status("RUNNING", 0));
        g_now += 600000;
        Retry::OnInbound(nullptr, "cloud", "dev-B", Status("IDLE", 0));
        Retry::Tick();
        Check(g_calls.empty(), "2: 进入 RUNNING 的任务不会重新下发");
        Check(!HasNotify("自动重试成功"), "2: 初始打印进入 RUNNING 不产生重试成功提示");
    }

    // --- 3: 报告错误会停止重试 -----------------------------------
    {
        ResetCalls();
        g_notifications.clear();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-C", "c.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-C", Echo("43000"));
        Retry::OnInbound(nullptr, "cloud", "dev-C", Status("PREPARE", 0));
        g_now += 7000;
        Retry::OnInbound(nullptr, "cloud", "dev-C", Status("IDLE", 1234));
        g_now += 3000;
        Retry::Tick();
        Check(g_calls.empty(), "3: print_error != 0 表示不重试");
        Check(!HasNotify("自动重试未成功"), "37: 初始打印的 print_error 不产生放弃提示");
    }

    // --- 4: 宿主发送 stop 表示用户取消 -------------------------------
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-D", "d.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-D", Echo("44000"));
        Retry::OnInbound(nullptr, "cloud", "dev-D", Status("PREPARE", 0));
        Retry::OnOutbound(nullptr, "cloud", "dev-D", "{\"print\":{\"command\":\"stop\",\"param\":\"\"}}", 0, 0);
        g_now += 7000;
        Retry::OnInbound(nullptr, "cloud", "dev-D", Status("IDLE", 0));
        g_now += 3000;
        Retry::Tick();
        Check(g_calls.empty(), "4: 宿主的 stop 会取消重试");
    }

    // --- 5: 四次静默取消, 三次重新下发, 然后放弃 --------------------
    {
        ResetCalls();
        g_notifications.clear();
        Retry::OnStartRequest(reinterpret_cast<void*>(0x2222), "bambu_network_start_print",
                              Params("dev-E", "e.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-E", Echo("45000"));
        for (int cycle = 0; cycle < 4; ++cycle) {
            Retry::OnInbound(nullptr, "cloud", "dev-E", Status("PREPARE", 0));
            g_now += 7000;
            Retry::OnInbound(nullptr, "cloud", "dev-E", Status("IDLE", 0));
            g_now += 3000;
            if (cycle < 3) g_echo_new_id = "4510" + std::to_string(cycle);
            Retry::Tick();
        }
        Check(g_cloud_calls == 3, "5: 四次静默取消中恰好发生 retry_max 次重新下发");
        printf("     重新下发次数: %d (预期为 3)\n", g_cloud_calls);
        Check(CountNotify("正在自动重试") == 3, "37: 每次排队重试各提示一次");
        Check(HasNotify("自动重试未成功，请手动重新发送"), "37: 达到重试上限后提示放弃");
    }

    // --- 6: auto_retry=0 -------------------------------------------------------
    {
        ResetCalls();
        g_notifications.clear();
        bspatch::g_cfg.auto_retry = false;
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-F", "f.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-F", Echo("46000"));
        Retry::OnInbound(nullptr, "cloud", "dev-F", Status("PREPARE", 0));
        g_now += 7000;
        Retry::OnInbound(nullptr, "cloud", "dev-F", Status("IDLE", 0));
        g_now += 3000;
        Retry::Tick();
        Check(g_calls.empty(), "6: auto_retry=0 时从不布防, 也从不重新下发");
        Check(g_notifications.empty(), "6: auto_retry=0 时也不产生提示");
        bspatch::g_cfg.auto_retry = true;
    }

    // --- 7: 局域网 start_local_print 任务经由同一导出重试 ---------------
    {
        ResetCalls();
        Retry::OnStartRequest(reinterpret_cast<void*>(0x3333), "bambu_network_start_local_print",
                              Params("dev-G", "g.3mf"));
        Retry::OnInbound(nullptr, "local", "dev-G", Echo("47000"));
        SilentCancel("dev-G");
        Retry::Tick();
        Check(g_local_calls == 1 && g_cloud_calls == 0 && g_record_calls == 0,
              "7: 局域网任务调用 start_local_print, 而不是 start_print");
        Check(g_calls.size() == 1 && g_calls[0].agent == reinterpret_cast<void*>(0x3333) &&
                  g_calls[0].filename == "g.3mf",
              "7: 局域网重试复用宿主参数");
    }

    // --- 8: start_local_print_with_record 使用五参数入口 ------------------
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_local_print_with_record", Params("dev-R1", "r1.3mf"));
        Retry::OnInbound(nullptr, "local", "dev-R1", Echo("47500"));
        SilentCancel("dev-R1");
        Retry::Tick();
        Check(g_record_calls == 1 && g_local_calls == 0 && g_cloud_calls == 0,
              "8: start_local_print_with_record 任务调用同名入口");
    }

    // --- 9: 插件返回非零会结束该任务 --------------------------------------
    {
        ResetCalls();
        g_next_rc = -5;
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-I", "i.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-I", Echo("49000"));
        SilentCancel("dev-I");
        Retry::Tick();
        g_next_rc = 0;
        g_now += 10000;
        Retry::Tick();
        Check(g_cloud_calls == 1, "9: 非零返回码会停止后续重新下发");
    }

    // --- 10: 重新下发后从未 prepare 会结束循环 ------------------
    {
        ResetCalls();
        bspatch::g_cfg.retry_prepare_timeout_ms = 10000;
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-J", "j.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-J", Echo("50000"));
        SilentCancel("dev-J");
        Retry::Tick();
        Check(g_cloud_calls == 1, "10: 第一次重新下发已发出");
        // 没有后续的 PREPARE; 任务 id 被吞掉了.
        g_now += 12000;
        Retry::Tick();
        Retry::OnInbound(nullptr, "cloud", "dev-J", Status("IDLE", 0));
        g_now += 3000;
        Retry::Tick();
        Check(g_cloud_calls == 1, "10: 从未到达 PREPARE 的重试不会被重复");
        bspatch::g_cfg.retry_prepare_timeout_ms = 60000;
    }

    // --- 11: 宿主开始新的打印会取消挂起的重试 ---------------------------
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-H2", "h2.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-H2", Echo("52000"));
        Retry::OnInbound(nullptr, "cloud", "dev-H2", Status("PREPARE", 0));
        g_now += 7000;
        Retry::OnInbound(nullptr, "cloud", "dev-H2", Status("IDLE", 0));
        // 用户在 retry_delay_ms 内再次点击打印: 上一次任务的挂起重试作废.
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-H2", "h2b.3mf"));
        g_now += 3000;
        Retry::Tick();
        Check(g_calls.empty(), "11: 宿主的新打印请求取消旧的挂起重试");
        Retry::OnInbound(nullptr, "cloud", "dev-H2", Echo("52100"));
        SilentCancel("dev-H2");
        Retry::Tick();
        Check(g_cloud_calls == 1 && g_calls.size() == 1 && g_calls[0].filename == "h2b.3mf",
              "11: 后续任务使用新的 PrintParams");
    }

    // --- 12: 已退役任务的迟到回显不会劫持下一个任务 --------
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-L", "l.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-L", Echo("51000"));
        SilentCancel("dev-L");
        g_echo_new_id = "51001";
        Retry::Tick();
        const std::string retried = "51001";
        Check(g_cloud_calls == 1, "12: 第一个任务已重新下发 (新 id 51001)");
        // 用户开始下一次打印; 随后打印机重新回显了早已放弃的任务.
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-L", "l2.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-L", Echo("52500"));
        Retry::OnInbound(nullptr, "cloud", "dev-L", Echo("51000"));
        Retry::OnInbound(nullptr, "cloud", "dev-L", Echo(retried.c_str()));
        SilentCancel("dev-L");
        Retry::Tick();
        Check(g_calls.size() == 1, "12: 重试的是活跃任务, 而不是已退役的任务");
        Check(g_calls.size() == 1 && g_calls[0].filename == "l2.3mf", "12: 活跃任务保留自己的参数");
    }

    // --- 13: 超出 retry_window_ms 的取消不是静默取消 -------------
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-M", "m.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-M", Echo("54000"));
        Retry::OnInbound(nullptr, "cloud", "dev-M", Status("PREPARE", 0));
        g_now += 61000;
        Retry::OnInbound(nullptr, "cloud", "dev-M", Status("IDLE", 0));
        g_now += 3000;
        Retry::Tick();
        Check(g_calls.empty(), "13: 超出时间窗的取消不会重试");
    }

    // --- 14: 未解析出原始导出时结束任务 ----------------------
    {
        ResetCalls();
        Retry::SetStartFunction("bambu_network_start_print", nullptr);
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-N", "n.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-N", Echo("55000"));
        SilentCancel("dev-N");
        Retry::Tick();
        Check(g_cloud_calls == 0, "14: 没有原始导出就不调用");
        Retry::OnInbound(nullptr, "cloud", "dev-N", Status("IDLE", 0));
        g_now += 3000;
        Retry::Tick();
        Check(g_cloud_calls == 0, "14: 任务被放弃, 而不是稍后重试");
        Retry::SetStartFunction("bambu_network_start_print", reinterpret_cast<void*>(&FakeStartPrint));
    }

    // --- 15: 已放弃任务的回显被忽略 -----------------------
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-O", "o.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-O", Echo("56000"));
        SilentCancel("dev-O");
        g_echo_new_id = "56001";
        Retry::Tick();
        bspatch::g_cfg.retry_prepare_timeout_ms = 10000;
        g_now += 12000;
        Retry::Tick();  // 没有后续的 PREPARE: 任务被放弃
        ResetCalls();
        Retry::OnInbound(nullptr, "cloud", "dev-O", Echo("56001"));
        Retry::OnInbound(nullptr, "cloud", "dev-O", Status("PREPARE", 0));
        g_now += 7000;
        Retry::OnInbound(nullptr, "cloud", "dev-O", Status("IDLE", 0));
        g_now += 3000;
        Retry::Tick();
        Check(g_calls.empty(), "15: 已结束的任务不会被迟到的回显再次布防");
        bspatch::g_cfg.retry_prepare_timeout_ms = 60000;
    }

    // --- 16: 不带错误码的 FAILED/FINISH 报告不算静默丢任务 ----
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-Q", "q.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-Q", Echo("58000"));
        Retry::OnInbound(nullptr, "cloud", "dev-Q", Status("PREPARE", 0));
        g_now += 7000;
        Retry::OnInbound(nullptr, "cloud", "dev-Q", Status("FAILED", 0));
        g_now += 3000;
        Retry::Tick();
        Check(g_calls.empty(), "16: 不带错误码的 FAILED 不会重试");
        Retry::OnInbound(nullptr, "cloud", "dev-Q", Status("FINISH", 0));
        g_now += 3000;
        Retry::Tick();
        Check(g_calls.empty(), "16: 不带错误码的 FINISH 不会重试");
    }

    // --- 17: 下载进度让重新下发的等待保持存活 --------------------
    {
        ResetCalls();
        bspatch::g_cfg.retry_prepare_timeout_ms = 20000;
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-R", "r.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-R", Echo("58500"));
        SilentCancel("dev-R");
        Retry::Tick();
        Check(g_cloud_calls == 1, "17: 第一次重试已发出");
        g_now += 10000;
        Retry::OnInbound(nullptr, "cloud", "dev-R",
                         "{\"print\":{\"gcode_state\":\"IDLE\",\"gcode_file_prepare_percent\":\"53\"}}");
        g_now += 10000;
        Retry::OnInbound(nullptr, "cloud", "dev-R",
                         "{\"print\":{\"gcode_state\":\"IDLE\",\"gcode_file_prepare_percent\":\"87\"}}");
        g_now += 10000;
        Retry::Tick();
        Check(g_cloud_calls == 1, "17: 下载进度使等待保持存活");
        Retry::OnInbound(nullptr, "cloud", "dev-R", Status("PREPARE", 0));
        g_now += 7000;
        Retry::OnInbound(nullptr, "cloud", "dev-R", Status("IDLE", 0));
        g_now += 3000;
        Retry::Tick();
        Check(g_cloud_calls == 2, "17: 重试的任务进入了 prepare, 因此重试继续");
        bspatch::g_cfg.retry_prepare_timeout_ms = 60000;
    }

    // --- 18: 毫无进展的重试会在超时后放弃 ----------
    {
        ResetCalls();
        bspatch::g_cfg.retry_prepare_timeout_ms = 10000;
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-S", "s.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-S", Echo("59000"));
        SilentCancel("dev-S");
        Retry::Tick();
        Check(g_cloud_calls == 1, "18: 第一次重试已发出");
        g_now += 12000;
        Retry::Tick();
        Check(g_cloud_calls == 1, "18: 超时后的沉默会结束重试");
        bspatch::g_cfg.retry_prepare_timeout_ms = 60000;
    }

    // --- 19: 宿主之后修改 PrintParams 不影响已捕获的副本 -------------
    {
        ResetCalls();
        bbl::PrintParams p = Params("dev-T", "t.3mf");
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", p);
        p.dev_id = "changed";
        p.filename = "changed.3mf";
        Retry::OnInbound(nullptr, "cloud", "dev-T", Echo("59500"));
        SilentCancel("dev-T");
        Retry::Tick();
        Check(g_calls.size() == 1 && g_calls[0].dev_id == "dev-T" && g_calls[0].filename == "t.3mf",
              "19: 捕获的请求是独立副本");
    }

    // --- 20: 重试调用返回非零时结束循环, 即使调用期间收到新任务回显 -------
    {
        ResetCalls();
        Retry::OnStartRequest(reinterpret_cast<void*>(0x4444), "bambu_network_start_print",
                              Params("dev-U", "u.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-U", Echo("60000"));
        SilentCancel("dev-U");
        // 假插件在调用期间发出新任务回显, 并让本次调用返回失败.
        g_next_rc = -7;
        g_echo_new_id = "60001";
        Retry::Tick();
        Check(g_cloud_calls == 1, "20: 重试调用已发出");
        Retry::OnInbound(nullptr, "cloud", "dev-U", Status("PREPARE", 0));
        g_now += 7000;
        Retry::OnInbound(nullptr, "cloud", "dev-U", Status("IDLE", 0));
        g_now += 3000;
        Retry::Tick();
        Check(g_cloud_calls == 1, "20: 非零返回导致本次循环结束, 不再重复调用");
    }

    // --- 21: 真实回显形态 (嵌套在 print 下, job_id 为数字) ----------------
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-V", "v.3mf"));
        Retry::OnInbound(nullptr, "local", "dev-V", EchoNested("30100"));
        Retry::OnInbound(nullptr, "local", "dev-V", Status("PREPARE", 0));
        g_now += 8000;
        Retry::OnInbound(nullptr, "local", "dev-V", Status("IDLE", 0));
        g_now += 3000;
        g_echo_new_id = "30101";
        Retry::Tick();
        Check(g_cloud_calls == 1 && g_calls.size() == 1 && g_calls[0].dev_id == "dev-V",
              "21: 嵌套回显与数字 job_id 正常武装并触发重新下发");
        Retry::OnInbound(nullptr, "local", "dev-V", Status("PREPARE", 0));
        g_now += 7000;
        Retry::OnInbound(nullptr, "local", "dev-V", Status("IDLE", 0));
        g_now += 3000;
        Retry::Tick();
        Check(g_cloud_calls == 2, "21: 连续第二次静默取消仍可重试");
    }

    // --- 22: 下载进度与 progress=0 同时出现时不能被误判为正在打印 ----------
    {
        ResetCalls();
        bspatch::g_cfg.retry_prepare_timeout_ms = 10000;
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-W", "w.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-W", Echo("30500"));
        SilentCancel("dev-W");
        Retry::Tick();
        Check(g_cloud_calls == 1, "22: 第一个任务已重新下发");
        g_now += 8000;
        Retry::OnInbound(nullptr, "cloud", "dev-W",
                         "{\"print\":{\"command\":\"push_status\",\"progress\":0,"
                         "\"gcode_file_prepare_percent\":\"87\"}}");
        g_now += 8000;
        Retry::Tick();
        Check(g_cloud_calls == 1, "22: 下载进度保持了等待, 未被 progress=0 误判为运行");
        Retry::OnInbound(nullptr, "cloud", "dev-W", Status("PREPARE", 0));
        g_now += 7000;
        Retry::OnInbound(nullptr, "cloud", "dev-W", Status("IDLE", 0));
        g_now += 3000;
        Retry::Tick();
        Check(g_cloud_calls == 2, "22: 下载完成后再次静默取消仍可重试");
        bspatch::g_cfg.retry_prepare_timeout_ms = 60000;
    }

    // --- 23: 宿主开始新打印后, 旧任务的迟到 IDLE 不得再排队重试 ----------
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-X", "x.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-X", Echo("61000"));
        Retry::OnInbound(nullptr, "cloud", "dev-X", Status("PREPARE", 0));
        // 用户在切片软件里重新开始打印: 新请求覆盖旧请求.
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-X", "x2.3mf"));
        g_now += 7000;
        Retry::OnInbound(nullptr, "cloud", "dev-X", Status("IDLE", 0));
        g_now += 6000;
        Retry::Tick();
        Check(g_cloud_calls == 0, "23: 旧任务的迟到 IDLE 不会触发重试");
        Retry::OnInbound(nullptr, "cloud", "dev-X", Echo("61001"));
        Retry::OnInbound(nullptr, "cloud", "dev-X", Status("PREPARE", 0));
        g_now += 8000;
        Retry::OnInbound(nullptr, "cloud", "dev-X", Status("IDLE", 0));
        g_now += 6000;
        g_echo_new_id = "61002";
        Retry::Tick();
        Check(g_cloud_calls == 1 && g_calls.size() == 1 && g_calls[0].filename == "x2.3mf",
              "23: 新任务自身静默取消时按新参数重试");
    }

    // --- 24: 重试调用进行期间宿主开始新打印, 旧任务不得继续 ------------
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-Y", "y.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-Y", Echo("62000"));
        SilentCancel("dev-Y");
        g_during_call = [] {
            Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-Y", "y2.3mf"));
        };
        Retry::Tick();
        Check(g_cloud_calls == 1, "24: 重试调用已发出");
        // 新打印的回显与静默取消按新任务处理.
        Retry::OnInbound(nullptr, "cloud", "dev-Y", Echo("62001"));
        SilentCancel("dev-Y");
        g_echo_new_id = "62002";
        Retry::Tick();
        Check(g_cloud_calls == 2 && g_calls.size() == 2 && g_calls[1].filename == "y2.3mf",
              "24: 新打印按新参数重试, 旧任务不会混用新请求");
    }

    // --- 25: 宿主报告发送失败后丢弃捕获的请求 --------------------------
    {
        ResetCalls();
        void* agent = reinterpret_cast<void*>(0x5555);
        Retry::OnStartRequest(agent, "bambu_network_start_print", Params("dev-Z", "z.3mf"));
        Retry::OnStartResult(agent, "bambu_network_start_print", -5);
        // 打印机仍可能收到了文件并回显, 后续静默取消也不能重发.
        Retry::OnInbound(nullptr, "cloud", "dev-Z", Echo("63000"));
        g_notifications.clear();
        SilentCancel("dev-Z");
        Retry::Tick();
        Check(g_cloud_calls == 0, "25: 宿主已报发送失败的任务不再自动重发");
        Check(g_notifications.empty(), "25: 无可重发请求时不提示正在重试");
    }

    // --- 26: 常驻的 prepare_percent=100 不能刷新等待超时 ----------------
    {
        ResetCalls();
        bspatch::g_cfg.retry_prepare_timeout_ms = 15000;
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-AA", "aa.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-AA", Echo("64000"));
        SilentCancel("dev-AA");
        Retry::Tick();
        Check(g_cloud_calls == 1, "26: 重试调用已发出");
        g_now += 8000;
        const char* stale =
            "{\"print\":{\"command\":\"push_status\",\"gcode_state\":\"IDLE\","
            "\"gcode_file_prepare_percent\":\"100\",\"progress\":0}}";
        Retry::OnInbound(nullptr, "cloud", "dev-AA", stale);
        g_now += 8000;
        Retry::OnInbound(nullptr, "cloud", "dev-AA", stale);
        Retry::Tick();
        Check(g_cloud_calls == 1, "26: 常驻下载百分比不会无限延长等待");
        bspatch::g_cfg.retry_prepare_timeout_ms = 60000;
    }

    // --- 27: 回显缺少 job_id 时退回 subtask_id; 两者都缺失则不武装 ------
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-BB", "bb.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-BB",
                         "{\"print\":{\"command\":\"project_file\",\"subtask_id\":\"65000\","
                         "\"result\":\"success\",\"reason\":\"success\"}}");
        SilentCancel("dev-BB");
        Retry::Tick();
        Check(g_cloud_calls == 1, "27: 仅含 subtask_id 的回显也能驱动重试");
        Retry::OnInbound(nullptr, "cloud", "dev-BB",
                         "{\"print\":{\"command\":\"project_file\",\"result\":\"success\"}}");
    }

    // --- 28: agent 销毁后挂起的重试被取消 ------------------------------
    {
        ResetCalls();
        void* agent = reinterpret_cast<void*>(0x7777);
        Retry::OnStartRequest(agent, "bambu_network_start_print", Params("dev-CC", "cc.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-CC", Echo("66000"));
        SilentCancel("dev-CC");
        Retry::OnAgentDestroyed(agent);
        Retry::Tick();
        Check(g_cloud_calls == 0, "28: agent 销毁后不再调用插件");
    }

    // --- 29: 重试回显晚于 PREPARE 时, 尝试计数与 PREPARE 时间不被重置 ----
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-DD", "dd.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-DD", Echo("67000"));
        SilentCancel("dev-DD");
        Retry::Tick();
        Check(g_cloud_calls == 1, "29: 第一次重试已发出");
        Retry::OnInbound(nullptr, "cloud", "dev-DD", Status("PREPARE", 0));
        Retry::OnInbound(nullptr, "cloud", "dev-DD", Echo("67001"));
        g_now += 7000;
        Retry::OnInbound(nullptr, "cloud", "dev-DD", Status("IDLE", 0));
        g_now += 3000;
        g_echo_new_id = "67002";
        Retry::Tick();
        Check(g_cloud_calls == 2, "29: 回显晚于 PREPARE 时仍保留尝试计数与状态");
    }

    // --- 30: 派发期间宿主开始新打印, 旧任务的回显被丢弃 ------------------
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-EE", "ee.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-EE", Echo("68000"));
        SilentCancel("dev-EE");
        g_during_call = [] {
            Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-EE", "ee2.3mf"));
            Retry::OnInbound(nullptr, "cloud", "dev-EE", Echo("68001"));
        };
        Retry::Tick();
        Check(g_cloud_calls == 1, "30: 重试调用已发出");
        Retry::OnInbound(nullptr, "cloud", "dev-EE", Status("PREPARE", 0));
        g_now += 7000;
        Retry::OnInbound(nullptr, "cloud", "dev-EE", Status("IDLE", 0));
        Retry::Tick();
        Check(g_cloud_calls == 1, "30: 被取代任务的回显不会触发第二次下发");
        Retry::OnInbound(nullptr, "cloud", "dev-EE", Echo("68002"));
        Retry::OnInbound(nullptr, "cloud", "dev-EE", Status("PREPARE", 0));
        g_now += 7000;
        Retry::OnInbound(nullptr, "cloud", "dev-EE", Status("IDLE", 0));
        g_now += 3000;
        g_echo_new_id = "68003";
        Retry::Tick();
        Check(g_cloud_calls == 2 && g_calls[1].filename == "ee2.3mf", "30: 新打印仍可按新参数重试");
    }

    // --- 31: 设备不匹配只作废槽位, 不摧毁另一设备的请求 ------------------
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-FF", "ff.3mf"));
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-GG", "gg.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-FF", Echo("69000"));
        SilentCancel("dev-FF");
        Retry::Tick();
        Check(g_cloud_calls == 0, "31: 设备不匹配时不下发");
        Retry::OnInbound(nullptr, "cloud", "dev-GG", Echo("69001"));
        SilentCancel("dev-GG");
        Retry::Tick();
        Check(g_cloud_calls == 1 && g_calls[0].filename == "gg.3mf", "31: 另一设备的请求仍然有效");
    }

    // 以下用例开启快速回放并注册插件原始 send 导出.
    bspatch::g_cfg.fast_retry = true;
    Retry::SetSendFunction("bambu_network_send_message", reinterpret_cast<void*>(&FakeSendCloud));
    Retry::SetSendFunction("bambu_network_send_message_to_printer", reinterpret_cast<void*>(&FakeSendLocal));

    // --- 32: 快速回放 (local), 新任务标识, ack -> PREPARE -> RUNNING ------
    {
        ResetCalls();
        g_notifications.clear();
        void* agent = reinterpret_cast<void*>(0x8888);
        Retry::OnStartRequest(agent, "bambu_network_start_local_print_with_record", Params("dev-FR1", "fr1.3mf"));
        Retry::OnInbound(nullptr, "local", "dev-FR1", EchoNested("70000"));
        SilentCancel("dev-FR1");
        Retry::Tick();
        Check(g_local_send_calls == 1 && g_cloud_send_calls == 0,
              "32: 快速回放走 send_message_to_printer");
        Check(g_calls.empty() && g_local_calls == 0 && g_record_calls == 0,
              "32: 快速回放不调用插件 start_print");
        Check(g_send_calls.size() == 1 && g_send_calls[0].dev_id == "dev-FR1" &&
                  g_send_calls[0].agent == agent && g_send_calls[0].qos == 0 && g_send_calls[0].flag == 0,
              "32: 快速回放使用宿主 agent / 任务设备 / qos=0 / flag=0");
        const std::string r = g_send_calls.empty() ? std::string() : g_send_calls[0].json;
        Check(Contains(r, "\"url\":\"ftp:///cache/3mf/a.3mf\"") &&
                  Contains(r, "\"command\":\"project_file\"") &&
                  Contains(r, "\"param\":\"Metadata/plate_1.gcode\""),
              "32: 快速回放保留 url / command / param");
        Check(!Contains(r, "\"result\"") && !Contains(r, "\"reason\""), "32: 快速回放不含 result/reason");
        Check(!Contains(r, "\"job_id\":70000") && !Contains(r, "\"subtask_id\":\"70000\""),
              "32: 快速回放不沿用被取消的旧任务标识");
        Check(Contains(r, "\"job_id\":70001,\"task_id\":\"70001\",\"subtask_id\":\"70001\","
                          "\"project_id\":\"70001\""),
              "32: 快速回放生成一致的新 job_id/task_id/subtask_id/project_id");
        Check(Contains(r, "\"timestamp\":") && Contains(r, "\"sequence_id\":\"900001\""),
              "32: 快速回放带新 timestamp 与 sequence_id");
        Check(HasNotify("正在自动重试（第 1/3 次）"), "32: 静默取消提示正在自动重试");

        // 新 id 的 success 回显: 只登记 ack, fast_pending 仍在, 不立即回退.
        g_now += 200;
        Retry::OnInbound(nullptr, "local", "dev-FR1", EchoNested("70001"));
        Retry::Tick();
        Check(g_local_send_calls == 1 && g_calls.empty(), "32: ack 后仍等待 PREPARE, 不重发也不调用插件");
        Check(!HasNotify("打印机准备中"), "32: ack 本身不算准备中");

        Retry::OnInbound(nullptr, "local", "dev-FR1", Status("PREPARE", 0));
        Check(HasNotify("已重新下发打印任务，打印机准备中（第 1/3 次）"), "32: PREPARE 提示准备中");
        Retry::OnInbound(nullptr, "local", "dev-FR1", Status("RUNNING", 0));
        Check(HasNotify("自动重试成功，已开始打印"), "32: RUNNING 提示重试成功");
        Check(g_calls.empty() && g_local_calls == 0 && g_record_calls == 0,
              "32: 成功路径从未调用插件 start_print");
        g_notifications.clear();
        Retry::OnInbound(nullptr, "local", "dev-FR1", Status("FAILED", 50348044));
        Check(!HasNotify("自动重试未成功"), "32: 成功打印后的正常失败不再提示重试未成功");
    }

    // --- 32b: 快速回放 (cloud) -------------------------------------------
    {
        ResetCalls();
        g_notifications.clear();
        void* agent = reinterpret_cast<void*>(0x7778);
        Retry::OnStartRequest(agent, "bambu_network_start_print", Params("dev-FR2", "fr2.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-FR2", EchoNested("71000"));
        SilentCancel("dev-FR2");
        Retry::Tick();
        Check(g_cloud_send_calls == 1 && g_local_send_calls == 0 && g_calls.empty(),
              "32b: 云端快速回放走 send_message 且不调用插件");
        Check(g_send_calls.size() == 1 && g_send_calls[0].dev_id == "dev-FR2" &&
                  g_send_calls[0].agent == agent,
              "32b: 云端快速回放参数正确");
        Check(!g_send_calls.empty() && Contains(g_send_calls[0].json, "\"job_id\":71001") &&
                  Contains(g_send_calls[0].json, "\"sequence_id\":\"900002\""),
              "32b: 云端快速回放生成新标识");
    }

    // --- 32c: 扁平回显也能回放, 通道按宿主入口选择 -----------------------
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_local_print", Params("dev-FR2C", "fr2c.3mf"));
        Retry::OnInbound(nullptr, "local", "dev-FR2C", Echo("71200"));
        SilentCancel("dev-FR2C");
        Retry::Tick();
        Check(g_local_send_calls == 1 && g_cloud_send_calls == 0,
              "32c: 扁平回显走本地 send_message_to_printer");
        Check(!g_send_calls.empty() && Contains(g_send_calls[0].json, "\"url\":\"ftp:///cache/3mf/a.3mf\""),
              "32c: 扁平回执已被改写为带 print 的回放");
        Retry::OnInbound(nullptr, "local", "dev-FR2C", Status("PREPARE", 0));
        Retry::OnInbound(nullptr, "local", "dev-FR2C", Status("RUNNING", 0));
    }

    // --- 32d: 云端入口即使只有本地回显也走 send_message -------------------
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-FR2D", "fr2d.3mf"));
        Retry::OnInbound(nullptr, "local", "dev-FR2D", EchoNested("71500"));
        SilentCancel("dev-FR2D");
        Retry::Tick();
        Check(g_cloud_send_calls == 1 && g_local_send_calls == 0 && g_calls.empty(),
              "32d: 通道由 start_print 决定, 不受回显到达通道影响");
        Retry::OnInbound(nullptr, "local", "dev-FR2D", Status("PREPARE", 0));
        Retry::OnInbound(nullptr, "local", "dev-FR2D", Status("RUNNING", 0));
    }

    // --- 33: 无回显 ack 超时 -> 回退插件一次 -----------------------------
    {
        ResetCalls();
        g_notifications.clear();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-FR3", "fr3.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-FR3", EchoNested("72000"));
        SilentCancel("dev-FR3");
        Retry::Tick();
        Check(g_cloud_send_calls == 1 && g_cloud_calls == 0, "33: 快速回放已发出");
        g_now += bspatch::g_cfg.fast_retry_ack_ms + 100;
        Retry::Tick();
        Check(g_cloud_calls == 1 && g_cloud_send_calls == 1, "33: 无回显超时后回退 start_print 一次");
        g_now += 5000;
        Retry::Tick();
        Check(g_cloud_calls == 1 && g_cloud_send_calls == 1, "33: fast_tried 防止再次回放");
    }

    // --- 33b: 有 success 回显但无 PREPARE -> no_prepare 超时回退 ----------
    {
        ResetCalls();
        g_notifications.clear();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-FR3B", "fr3b.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-FR3B", EchoNested("72500"));
        SilentCancel("dev-FR3B");
        Retry::Tick();
        Check(g_cloud_send_calls == 1 && g_cloud_calls == 0, "33b: 快速回放已发出");
        g_now += 500;
        Retry::OnInbound(nullptr, "cloud", "dev-FR3B", EchoNested("72501"));
        Check(g_cloud_send_calls == 1 && g_cloud_calls == 0, "33b: success 回显不立即回退");
        g_now += bspatch::g_cfg.fast_retry_ack_ms + 100;
        Retry::Tick();
        Check(g_cloud_calls == 1 && g_cloud_send_calls == 1, "33b: 有回显但无 PREPARE 时超时回退 start_print 一次");
        // 插件重发产生的全新 id 回显命中 continuation, 保留 attempt.
        Retry::OnInbound(nullptr, "cloud", "dev-FR3B", EchoNested("99123"));
    }

    // --- 34: 回显 result=failed -> 回退插件 ------------------------------
    {
        ResetCalls();
        g_notifications.clear();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-FR4", "fr4.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-FR4", EchoNested("73000"));
        SilentCancel("dev-FR4");
        Retry::Tick();
        Check(g_cloud_send_calls == 1 && g_cloud_calls == 0, "34: 快速回放已发出");
        Retry::OnInbound(nullptr, "cloud", "dev-FR4",
                         "{\"print\":{\"command\":\"project_file\",\"result\":\"failed\",\"reason\":\"bad\","
                         "\"job_id\":73001}}");
        g_now += 10;
        Retry::Tick();
        Check(g_cloud_calls == 1 && g_cloud_send_calls == 1, "34: 回显失败后回退 start_print 一次");
        g_now += 10;
        Retry::Tick();
        Check(g_cloud_calls == 1, "34: 回退后不再重复");
    }

    // --- 35: send 返回 -1 -> 下一次 Tick 走 start_print 一次 --------------
    {
        ResetCalls();
        g_notifications.clear();
        g_send_rc = -1;
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-FR5", "fr5.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-FR5", EchoNested("74000"));
        SilentCancel("dev-FR5");
        Retry::Tick();
        Check(g_cloud_send_calls == 1 && g_cloud_calls == 0, "35: 快速回放调用一次并返回失败");
        g_send_rc = 0;
        Retry::Tick();
        Check(g_cloud_calls == 1 && g_cloud_send_calls == 1, "35: send 失败后下一 Tick 走 start_print 一次");
        g_now += 10;
        Retry::Tick();
        Check(g_cloud_calls == 1, "35: 回退后不再重复");
    }

    // --- 36: fast_retry=0 走原插件路径 ----------------------------------
    {
        ResetCalls();
        g_notifications.clear();
        bspatch::g_cfg.fast_retry = false;
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-FR6", "fr6.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-FR6", EchoNested("75000"));
        SilentCancel("dev-FR6");
        Retry::Tick();
        Check(g_cloud_send_calls == 0 && g_cloud_calls == 1, "36: fast_retry=0 只走插件路径");
        bspatch::g_cfg.fast_retry = true;
    }

    // --- 38: notify=0 时不产生任何提示 ----------------------------------
    {
        ResetCalls();
        g_notifications.clear();
        bspatch::g_cfg.notify = false;
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-FR8", "fr8.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-FR8", EchoNested("76000"));
        SilentCancel("dev-FR8");
        Retry::Tick();
        Check(g_cloud_send_calls == 1, "38: 关闭提示不影响快速回放");
        Check(g_notifications.empty(), "38: notify=0 时不调用提示");
        bspatch::g_cfg.notify = true;
    }

    // --- 39: 回放载荷无法解析 -> 回退插件 --------------------------------
    {
        ResetCalls();
        g_notifications.clear();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-FR9", "fr9.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-FR9",
                         "{\"print\":[],\"command\":\"project_file\",\"result\":\"success\","
                         "\"job_id\":77000,\"url\":\"ftp:///cache/3mf/x.3mf\"}");
        SilentCancel("dev-FR9");
        Retry::Tick();
        Check(g_cloud_send_calls == 0 && g_cloud_calls == 1, "39: 载荷无法构造回放时回退插件");
    }

    // --- 40: send 返回失败但调用期间已收到 PREPARE -> 不得重复下发 --------
    {
        ResetCalls();
        g_send_rc = -1;
        g_during_send = [] { Retry::OnInbound(nullptr, "local", "dev-FR10", Status("PREPARE", 0)); };
        Retry::OnStartRequest(nullptr, "bambu_network_start_local_print_with_record",
                              Params("dev-FR10", "fr10.3mf"));
        Retry::OnInbound(nullptr, "local", "dev-FR10", EchoNested("78000"));
        SilentCancel("dev-FR10");
        Retry::Tick();
        Check(g_local_send_calls == 1 && g_local_calls == 0 && g_record_calls == 0 && g_cloud_calls == 0,
              "40: send 返回失败但 PREPARE 已到达时不回退重复下发");
        g_now += 5000;
        Retry::Tick();
        Check(g_local_calls == 0 && g_record_calls == 0 && g_cloud_calls == 0, "40: 后续 Tick 也不会再次下发");
    }

    // --- 41: send 调用期间收到 rejected 且返回 0 -> 立即回退, 不等待 60s --
    {
        ResetCalls();
        g_send_rc = 0;
        g_during_send = [] {
            Retry::OnInbound(nullptr, "cloud", "dev-FR11",
                             "{\"print\":{\"command\":\"project_file\",\"result\":\"failed\","
                             "\"job_id\":79001}}");
        };
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-FR11", "fr11.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-FR11", EchoNested("79000"));
        SilentCancel("dev-FR11");
        Retry::Tick();
        Check(g_cloud_send_calls == 1 && g_cloud_calls == 0, "41: 回放期间收到拒绝回显");
        Retry::Tick();
        Check(g_cloud_calls == 1 && g_cloud_send_calls == 1, "41: 拒绝后下一 Tick 立即回退插件, 不等待 prepare 超时");
    }

    // --- 42: PREPARE 先于回显到达, 第二次回放不复用上次的 replay id ------
    {
        ResetCalls();
        Retry::OnStartRequest(nullptr, "bambu_network_start_print", Params("dev-FR12", "fr12.3mf"));
        Retry::OnInbound(nullptr, "cloud", "dev-FR12", EchoNested("80000"));
        SilentCancel("dev-FR12");
        Retry::Tick();
        Check(g_send_calls.size() == 1 && Contains(g_send_calls[0].json, "\"job_id\":80001"),
              "42: 第一次回放生成 80001");
        // 没有 success 回显, 直接 PREPARE 接管.
        Retry::OnInbound(nullptr, "cloud", "dev-FR12", Status("PREPARE", 0));
        g_now += 7000;
        Retry::OnInbound(nullptr, "cloud", "dev-FR12", Status("IDLE", 0));
        g_now += 3000;
        Retry::Tick();
        Check(g_send_calls.size() == 2 && Contains(g_send_calls[1].json, "\"job_id\":80002"),
              "42: 第二次回放跳过已用的 80001");
    }

    Log::Flush();
    const std::wstring path = log_dir + L"\\bs_patch_" + std::to_wstring(GetCurrentProcessId()) + L".log";
    const std::string log = ReadText(path);
    DeleteFileW(path.c_str());

    Check(Contains(log, "retry: start request kind=bambu_network_start_print dev=dev-A"),
          "日志: 捕获宿主请求行");
    Check(Contains(log, "retry: armed dev=dev-A channel=cloud job_id=41000"), "日志: arm 行");
    Check(Contains(log, "retry: prepare dev=dev-A"), "日志: prepare 行");
    Check(Contains(log, "retry: silent cancel dev=dev-A after_prepare=7000ms print_error=none attempt=1/3"),
          "日志: silent cancel 行");
    Check(Contains(log, "retry: dispatch dev=dev-A channel=cloud kind=bambu_network_start_print attempt=1/3 "
                        "job_id=41000 rc=0"),
          "日志: dispatch 行");
    Check(Contains(log, "retry: redispatched dev=dev-A channel=cloud job_id=41000->41100 attempt=1/3"),
          "日志: redispatched 行");
    Check(Contains(log, "retry: running dev=dev-B"), "日志: running 行");
    Check(Contains(log, "retry: give up dev=dev-C reason=print_error=1234"), "日志: 因 print_error 放弃");
    Check(Contains(log, "retry: host stop observed dev=dev-D"), "日志: host stop 行");
    Check(Contains(log, "retry: give up dev=dev-E reason=limit attempt=3/3"), "日志: 因达到重试上限放弃");
    Check(Contains(log, "retry: disabled by config"), "日志: 配置禁用行");
    Check(Contains(log, "retry: give up dev=dev-I reason=start_failed rc=-5"), "日志: 因插件失败放弃");
    Check(Contains(log, "retry: give up dev=dev-J reason=no_prepare_after_dispatch"),
          "日志: 重试被吞掉时放弃");
    Check(Contains(log, "retry: give up dev=dev-M reason=window"), "日志: 超出时间窗时放弃");
    Check(Contains(log, "retry: give up dev=dev-N reason=no_start_fn kind=bambu_network_start_print"),
          "日志: 没有原始导出时放弃");
    Check(Contains(log, "retry: ignore project_file for retired job_id="), "日志: 已退役任务的回显被忽略");
    Check(Contains(log, "retry: ignore project_file for finished job_id="), "日志: 已结束任务的回显被忽略");
    Check(Contains(log, "retry: give up dev=dev-S reason=no_prepare_after_dispatch"),
          "日志: 重试在超时后仍无动静时放弃");

    Check(Contains(log, "retry: start failed rc=-5, captured request discarded"),
          "日志: 宿主发送失败后丢弃请求");
    Check(Contains(log, "retry: agent destroyed, pending retry cancelled"),
          "日志: agent 销毁时取消挂起重试");
    Check(Contains(log, "retry: ignore project_file without job_id"),
          "日志: 无任务身份的回显被忽略");
    Check(Contains(log, "retry: armed dev=dev-BB channel=cloud job_id=65000"),
          "日志: 缺少 job_id 时退回 subtask_id");
    Check(Contains(log, "retry: give up dev=dev-AA reason=no_prepare_after_dispatch"),
          "日志: 常驻下载百分比不会阻止超时放弃");
    Check(Contains(log, "retry: silent cancel dev=dev-DD after_prepare=7000ms print_error=none attempt=2/3"),
          "日志: 回显晚于 PREPARE 时尝试计数延续到第 2 次");
    Check(Contains(log, "retry: ignore echo of the superseded task job_id=68001"),
          "日志: 被取代任务的回显被丢弃");
    Check(Contains(log, "retry: ignore dev=dev-FF reason=request_dev_mismatch req_dev=dev-GG"),
          "日志: 设备不匹配只作废槽位");

    Check(Contains(log, "fast_retry: replay dev=dev-FR1 channel=local job_id=70000 attempt=1/3 rc=0"),
          "日志: 本地快速回放行");
    Check(Contains(log, "fast_retry: ack dev=dev-FR1 job_id=70001"), "日志: 快速回放 ack 行");
    Check(Contains(log, "fast_retry: accepted dev=dev-FR1 job_id=70001"), "日志: 快速回放 accepted 行");
    Check(Contains(log, "fast_retry: replay dev=dev-FR2 channel=cloud job_id=71000 attempt=1/3 rc=0"),
          "日志: 云端快速回放行");
    Check(Contains(log, "fast_retry: fallback dev=dev-FR3 reason=no_ack attempt=1/3"),
          "日志: 无回显超时回退行");
    Check(Contains(log, "fast_retry: ack dev=dev-FR3B job_id=72501"), "日志: 有回显时登记 ack");
    Check(Contains(log, "fast_retry: fallback dev=dev-FR3B reason=no_prepare attempt=1/3"),
          "日志: 有回显无 PREPARE 超时回退行");
    Check(Contains(log, "retry: redispatched dev=dev-FR3B channel=cloud job_id=72501->99123 attempt=1/3"),
          "日志: 回退后插件新回显继承尝试计数");
    Check(Contains(log, "fast_retry: fallback dev=dev-FR4 reason=rejected result=failed"),
          "日志: 回放被拒绝后回退行");
    Check(Contains(log, "fast_retry: fallback dev=dev-FR5 reason=send_failed rc=-1"),
          "日志: send 失败后回退行");
    Check(Contains(log, "fast_retry: fallback dev=dev-FR9 reason=bad_payload attempt=1/3"),
          "日志: 回放载荷无法构造时回退行");
    Check(Contains(log, "fast_retry: fallback dev=dev-FR11 reason=rejected result=failed"),
          "日志: 调用期间拒绝回显同样登记回退");

    Log::Shutdown();
    printf("RESULT: %s (%d 个失败)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}
