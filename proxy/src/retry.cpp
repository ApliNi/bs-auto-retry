#include "retry.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "common.h"
#include "log.h"
#include "notify.h"

// 对打印任务在准备阶段被静默取消的情况执行自动重试.
//
// 现象: 文件完整到达, 打印机进入 PREPARE 后数秒退回 IDLE, 无 print_error,
// 无 fail_reason, 无新 HMS; host 已收到插件返回的 0 并转入状态监控.
//
// 做法: 在 host 每次调用插件的 start_print / start_local_print* 时捕获完整
// PrintParams. 判定为静默取消后等待 retry_delay_ms, 再由 worker 线程直接调用
// 同一个插件的原始导出, 重新走一遍插件自己的任务登记与文件上传流程, 从而得到
// 一个全新的任务身份. 这样无论云端还是局域网路径, 都不依赖对 project_file
// 报文的改写.
//
// 下方每个入口点都会由 host, 插件的网络线程或代理 worker 调用, 因此状态受
// mutex 保护, 不允许任何异常跨越边界, 并且持有锁时绝不调用插件或发送函数.

namespace {

// 跨任务记住的 job id: 已经结束的任务的迟到回显绝不能启动第二个重试循环,
// 即使用户已经开始了新任务也不行.
constexpr size_t kRetiredMax = 16;
constexpr size_t kReplayMaxBytes = 64 * 1024;

// ---------------------------------------------------------------------------
// 最小化的 JSON 扫描. 报文由 host 和打印机构造的良好格式文档; 只需要读取
// 少量字段与 command 值, 无需完整解析器.
// ---------------------------------------------------------------------------

void SkipWs(const std::string& s, size_t& i) {
    while (i < s.size()) {
        const char c = s[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
        ++i;
    }
}

// i 指向起始引号; 返回紧邻结束引号之后的索引.
size_t SkipString(const std::string& s, size_t i) {
    ++i;
    while (i < s.size()) {
        if (s[i] == '\\') {
            i += 2;
            continue;
        }
        if (s[i] == '"') return i + 1;
        ++i;
    }
    return s.size();
}

std::string Unescape(const std::string& s, size_t begin, size_t end) {
    std::string out;
    out.reserve(end > begin ? end - begin : 0);
    for (size_t i = begin; i < end; ++i) {
        if (s[i] != '\\' || i + 1 >= end) {
            out.push_back(s[i]);
            continue;
        }
        const char e = s[++i];
        switch (e) {
            case 'n': out.push_back('\n'); break;
            case 't': out.push_back('\t'); break;
            case 'r': out.push_back('\r'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'u':
                // 我们读取的字段中预期不会出现非 ASCII 转义; 这些转义会原样
                // 保留, 而不解码为码点.
                out.push_back('u');
                for (int k = 0; k < 4 && i + 1 < end; ++k) out.push_back(s[++i]);
                break;
            default: out.push_back(e); break;  // \" \\ \/ 以及其他未知字符
        }
    }
    return out;
}

// 跳过从 s[i] 开始的一个 JSON 值; 返回其之后的索引.
size_t SkipValue(const std::string& s, size_t i) {
    if (i >= s.size()) return s.size();
    const char c = s[i];
    if (c == '"') return SkipString(s, i);
    if (c == '{' || c == '[') {
        int depth = 0;
        while (i < s.size()) {
            const char d = s[i];
            if (d == '"') {
                i = SkipString(s, i);
                continue;
            }
            if (d == '{' || d == '[') {
                ++depth;
                ++i;
                continue;
            }
            if (d == '}' || d == ']') {
                --depth;
                ++i;
                if (depth <= 0) return i;
                continue;
            }
            ++i;
        }
        return s.size();
    }
    while (i < s.size()) {
        const char d = s[i];
        if (d == ',' || d == '}' || d == ']' || d == ' ' || d == '\t' || d == '\r' || d == '\n') break;
        ++i;
    }
    return i;
}

struct Member {
    size_t key_begin = 0;  // 键的第一个字符
    size_t key_end = 0;    // 键的结束引号索引
    size_t value_pos = 0;  // 值的第一个字节
    size_t value_end = 0;  // 紧随值之后的位置
    bool quoted = false;
};

// 遍历一个对象的成员; cursor 从其 '{' 之后开始, 结束时位于本次返回值的
// 紧邻之后. 在对象的 '}' 处 (或遇到任何畸形内容时) 返回 false.
bool NextMember(const std::string& s, size_t& cursor, Member& m) {
    for (;;) {
        SkipWs(s, cursor);
        if (cursor >= s.size() || s[cursor] == '}') return false;
        if (s[cursor] == ',') {
            ++cursor;
            continue;
        }
        break;
    }
    if (s[cursor] != '"') return false;
    m.key_begin = cursor + 1;
    size_t after_key = SkipString(s, cursor);
    if (after_key == s.size() && s[after_key - 1] != '"') return false;
    m.key_end = after_key - 1;
    SkipWs(s, after_key);
    if (after_key >= s.size() || s[after_key] != ':') return false;
    size_t v = after_key + 1;
    SkipWs(s, v);
    if (v >= s.size()) return false;
    const size_t vend = SkipValue(s, v);
    if (vend <= v) return false;  // 畸形值: 停止而不是原地打转
    m.value_pos = v;
    m.value_end = vend;
    m.quoted = s[v] == '"';
    cursor = vend;
    return true;
}

bool KeyIs(const std::string& json, const Member& m, const char* key) {
    const size_t len = strlen(key);
    return m.key_end >= m.key_begin && m.key_end - m.key_begin == len &&
           json.compare(m.key_begin, len, key) == 0;
}

// 在以 s[begin] == '{' 开始的对象中查找成员.
bool FindInObject(const std::string& s, size_t begin, size_t limit, const char* key, Member& out) {
    if (begin >= s.size() || s[begin] != '{') return false;
    size_t cursor = begin + 1;
    Member m;
    while (cursor < limit && NextMember(s, cursor, m)) {
        if (KeyIs(s, m, key)) {
            out = m;
            return true;
        }
    }
    return false;
}

// 打印机的 push_status 把所有状态字段嵌套在 "print" 下
// ({"print":{"gcode_state":"IDLE",...}}), 而命令和回显是扁平结构, 因此查找
// 会继续深入到这一个嵌套对象.
bool FindMember(const std::string& json, const char* key, Member& out) {
    if (FindInObject(json, 0, json.size(), key, out)) return true;
    Member print;
    if (!FindInObject(json, 0, json.size(), "print", print)) return false;
    if (print.quoted || print.value_pos >= json.size() || json[print.value_pos] != '{') return false;
    return FindInObject(json, print.value_pos, print.value_end, key, out);
}

bool FindStringValue(const std::string& json, const char* key, std::string& out) {
    Member m;
    if (!FindMember(json, key, m)) return false;
    if (m.quoted) {
        out = Unescape(json, m.value_pos + 1, m.value_end - 1);
        return true;
    }
    out = json.substr(m.value_pos, m.value_end - m.value_pos);
    return !out.empty();
}

bool FindIntValue(const std::string& json, const char* key, int& out) {
    Member m;
    if (!FindMember(json, key, m)) return false;
    const std::string raw = m.quoted ? json.substr(m.value_pos + 1, m.value_end - m.value_pos - 2)
                                     : json.substr(m.value_pos, m.value_end - m.value_pos);
    if (raw.empty()) return false;
    char* end = nullptr;
    const long long v = strtoll(raw.c_str(), &end, 10);
    if (end == raw.c_str()) return false;
    out = static_cast<int>(v);
    return true;
}

// {"command":"stop"} 会在任意深度被检查: host 在一条路径上把 stop 包装在
// {"print":{"command":"stop",...}} 中, 在另一条路径上则扁平发送. 这里使用
// 子串扫描是安全的, 因为字符串中的转义引号 ("command") 绝不会包含此处查找
// 的未转义序列 "\"command\""; 每个命中随后都会按 key-colon-string 校验.
bool HasCommandDeep(const std::string& json, const char* value) {
    static const char kKey[] = "\"command\"";
    const size_t key_len = sizeof(kKey) - 1;
    const size_t len = strlen(value);
    for (size_t pos = json.find(kKey); pos != std::string::npos; pos = json.find(kKey, pos + 1)) {
        size_t i = pos + key_len;
        SkipWs(json, i);
        if (i >= json.size() || json[i] != ':') continue;
        ++i;
        SkipWs(json, i);
        if (i >= json.size() || json[i] != '"') continue;
        const size_t end = SkipString(json, i);
        if (end <= i + 1 || json[end - 1] != '"') continue;
        if (end - 1 - (i + 1) == len && json.compare(i + 1, len, value) == 0) return true;
    }
    return false;
}

// 由打印机成功回显的 project_file 命令构造快速回放报文. 实测表明原样重放
// 同一条命令 (相同 job_id) 会被打印机视为已处理过的任务: 仍回 result:success
// 但不再进入 PREPARE. 因此必须生成新的任务标识 (job_id / task_id /
// subtask_id / project_id), 其余字段 (特别是签名 url 与 md5) 原样保留; 仅
// 去掉 result / reason / sequence_id / timestamp / 身份字段, 再追加新的身份
// 与时间戳.
bool BuildReplay(const std::string& src, uint64_t id, uint64_t seq, uint64_t timestamp, std::string& out) {
    std::string command;
    std::string url;
    if (!FindStringValue(src, "command", command) || command != "project_file") return false;
    if (!FindStringValue(src, "url", url) || url.empty()) return false;
    Member print;
    size_t cursor = 0;
    if (FindInObject(src, 0, src.size(), "print", print)) {
        if (print.quoted || print.value_pos >= src.size() || src[print.value_pos] != '{') return false;
        cursor = print.value_pos + 1;
    } else {
        // 个别固件/通道回显为顶层扁平结构: 直接以顶层对象为命令体.
        SkipWs(src, cursor);
        if (cursor >= src.size() || src[cursor] != '{') return false;
        cursor += 1;
    }

    std::string body;
    Member m;
    while (NextMember(src, cursor, m)) {
        if (KeyIs(src, m, "result") || KeyIs(src, m, "reason") || KeyIs(src, m, "sequence_id") ||
            KeyIs(src, m, "job_id") || KeyIs(src, m, "task_id") || KeyIs(src, m, "subtask_id") ||
            KeyIs(src, m, "project_id") || KeyIs(src, m, "timestamp"))
            continue;
        if (!body.empty()) body += ',';
        body += '"';
        body.append(src, m.key_begin, m.key_end - m.key_begin);
        body += "\":";
        body.append(src, m.value_pos, m.value_end - m.value_pos);
    }
    if (body.empty()) return false;

    char id_buf[32];
    char seq_buf[32];
    char ts_buf[32];
    snprintf(id_buf, sizeof(id_buf), "%llu", static_cast<unsigned long long>(id));
    snprintf(seq_buf, sizeof(seq_buf), "%llu", static_cast<unsigned long long>(seq));
    snprintf(ts_buf, sizeof(ts_buf), "%llu", static_cast<unsigned long long>(timestamp));
    out = "{\"print\":{";
    out += body;
    // 真实回显的类型: job_id 为数字, task_id/subtask_id/project_id 为数字字符
    // 串, timestamp 为数字, sequence_id 为字符串.
    out += ",\"job_id\":";
    out += id_buf;
    out += ",\"task_id\":\"";
    out += id_buf;
    out += "\",\"subtask_id\":\"";
    out += id_buf;
    out += "\",\"project_id\":\"";
    out += id_buf;
    out += "\",\"timestamp\":";
    out += ts_buf;
    out += ",\"sequence_id\":\"";
    out += seq_buf;
    out += "\"}}";
    return true;
}

// ---------------------------------------------------------------------------
// 状态
// ---------------------------------------------------------------------------

// 最近一次宿主下发请求: 失败时用它重新调用插件的原始导出.
struct Request {
    bool valid = false;
    std::string kind;  // 导出名称
    void* agent = nullptr;
    bbl::PrintParams params;
};

struct Job {
    bool active = false;
    bool dead = false;
    std::string dev;
    std::string channel;  // "cloud" 或 "local"
    std::string job_id;
    int attempt = 0;
    uint64_t prepare_ms = 0;
    uint64_t retry_at = 0;
    // 已发出一次重试, 正在等待打印机进入 PREPARE. 吞掉新任务的打印机永远
    // 不会报告 PREPARE, 必须据此结束循环.
    uint64_t awaiting_prepare_ms = 0;
    int prepare_percent_seen = -1;
    bool saw_running = false;
    bool cancelled = false;
    // 已由本模块发出重试调用, 等待插件生成的新任务 id 回显.
    bool expecting = false;
    // 任务槽位的代数: 重试调用在锁外执行时, 若槽位被宿主的新打印替换就不
    // 能再改动它.
    uint64_t token = 0;
    // 打印机成功回显 / host 下发的 project_file 原 JSON; 快速回放时复用其
    // 中的命令字段与签名 URL.
    std::string replay_json;
    // 本次快速回放生成的任务 id: 只接受匹配该 id 的回显.
    std::string replay_id;
    // 已发出快速回放, 正在等待打印机回显.
    bool fast_pending = false;
    // 本次尝试已试过快速回放, 防止回退后死循环.
    bool fast_tried = false;
    // 已收到打印机对快速回放的 success 回显 (仍需 PREPARE/RUNNING 才算
    // 被真正接管).
    bool fast_ack_seen = false;
    uint64_t fast_ack_deadline = 0;
};

struct State {
    std::mutex mu;
    Job job;
    std::vector<std::string> retired;
    // 本进程已用于快速回放的任务 id; 与 retired 不同, 这些 id 的回显必须被
    // 接受, 但下一次回放要避开它们.
    std::vector<std::string> used_replay_ids;
    Request request;
    uint64_t next_token = 0;
    // 宿主开始新打印会推进代数; 派发调用在锁外执行, 期间到达的旧任务回显
    // 必须按代数识别并丢弃, 否则会以新请求重新武装旧任务.
    uint64_t generation = 0;
    uint64_t dispatch_gen = 0;
    bool in_dispatch = false;
    // 快速回放的 sequence_id 计数.
    uint64_t next_seq = 0;
    // host 解析导出时由 hooks.cpp 写入, 由 worker 线程读取: 原子操作防止
    // 指针被看到未完全发布的状态.
    std::atomic<void*> start_print{nullptr};
    std::atomic<void*> start_local_print{nullptr};
    std::atomic<void*> start_local_print_with_record{nullptr};
    std::atomic<void*> send_message{nullptr};
    std::atomic<void*> send_to_printer{nullptr};
    std::atomic<uint64_t (*)()> clock_fn{nullptr};
    std::atomic<bool> disabled_logged{false};
};

// 仅使用函数内静态变量: DllMain 期间不初始化任何内容, 因此模块无需自身的
// 启动步骤.
State& S() {
    static State state;
    return state;
}

uint64_t Now() {
    uint64_t (*fn)() = S().clock_fn.load();
    return fn ? fn() : Log::NowMs();
}

void LogDisabledOnce() {
    if (S().disabled_logged.exchange(true)) return;
    Log::Write("retry: disabled by config");
}

// 结束当前任务槽位并释放捕获的请求: 已经放弃的任务的迟到回显必须能被识别,
// 而不是启动新的循环.
void Kill(State& st) {
    Job& job = st.job;
    job.dead = true;
    job.active = false;
    job.retry_at = 0;
    job.prepare_ms = 0;
    job.awaiting_prepare_ms = 0;
    job.expecting = false;
    job.saw_running = false;
    job.replay_json.clear();
    job.replay_id.clear();
    job.fast_pending = false;
    job.fast_ack_deadline = 0;
    job.fast_ack_seen = false;
    job.fast_tried = false;
    st.request.valid = false;
    st.request.kind.clear();
    st.request.agent = nullptr;
    st.request.params = bbl::PrintParams{};
}

// ---------------------------------------------------------------------------
// 屏幕提示. Notify::Show 为非阻塞异步调用; 未启用时完全不触碰通知模块.
// ---------------------------------------------------------------------------

void NotifyText(const std::string& utf8, int duration_ms) {
    if (!bspatch::g_cfg.notify) return;
    try {
        Notify::Show(utf8, duration_ms);
    } catch (...) {
    }
}

void NotifyRetrying(int attempt, int max_retry) {
    char buf[256];
    snprintf(buf, sizeof(buf), "打印机丢弃了打印任务，正在自动重试（第 %d/%d 次）", attempt, max_retry);
    NotifyText(buf, bspatch::g_cfg.notify_duration_ms);
}

void NotifyPreparing(int attempt, int max_retry) {
    char buf[256];
    snprintf(buf, sizeof(buf), "已重新下发打印任务，打印机准备中（第 %d/%d 次）", attempt, max_retry);
    NotifyText(buf, bspatch::g_cfg.notify_duration_ms);
}

void NotifyRetrySucceeded() {
    NotifyText("自动重试成功，已开始打印", bspatch::g_cfg.notify_duration_ms);
}

// 仅对已开始重试 (attempt > 0) 的任务提示放弃; 初始任务失败不打扰用户.
void NotifyGaveUp(const Job& job) {
    if (job.attempt <= 0) return;
    NotifyText("自动重试未成功，请手动重新发送", bspatch::g_cfg.notify_duration_ms);
}

bool IsRetired(const State& st, const std::string& job_id) {
    if (job_id.empty()) return false;
    for (const std::string& id : st.retired)
        if (id == job_id) return true;
    return false;
}

void PushRetired(State& st, const std::string& job_id) {
    if (job_id.empty() || IsRetired(st, job_id)) return;
    st.retired.push_back(job_id);
    if (st.retired.size() > kRetiredMax) st.retired.erase(st.retired.begin());
}

bool IsReplayIdUsed(const State& st, uint64_t id) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(id));
    if (IsRetired(st, buf)) return true;
    for (const std::string& used : st.used_replay_ids)
        if (used == buf) return true;
    return false;
}

// 快速回放的新任务 id. 以当前任务 id 加一开始, 跳过已退役或已用于回放的
// id, 保证跨进程与跨重试不复用打印机已处理过的 id; 任务 id 非数字时退回
// 进程唯一的高位段基数.
uint64_t NextReplayId(State& st, const std::string& old_id) {
    char* end = nullptr;
    const unsigned long long parsed = strtoull(old_id.c_str(), &end, 10);
    if (!old_id.empty() && end != old_id.c_str() && *end == '\0' && parsed > 0 && parsed < 900000000ull) {
        uint64_t id = parsed + 1;
        while (id == parsed || IsReplayIdUsed(st, id)) ++id;
        return id;
    }
    static const uint64_t base =
        900000000ull +
        (static_cast<uint64_t>(time(nullptr)) * 1000ull + static_cast<uint64_t>(GetCurrentProcessId())) % 80000000ull;
    uint64_t id = base + ++st.next_seq;
    while (IsReplayIdUsed(st, id)) ++id;
    return id;
}

void RememberReplayId(State& st, uint64_t id) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(id));
    st.used_replay_ids.push_back(buf);
    if (st.used_replay_ids.size() > kRetiredMax) st.used_replay_ids.erase(st.used_replay_ids.begin());
}

void Arm(void* agent, const std::string& channel, const std::string& dev, const std::string& json) {
    (void)agent;
    std::string job_id;
    std::string subtask_id;
    FindStringValue(json, "job_id", job_id);
    FindStringValue(json, "subtask_id", subtask_id);
    std::string url;
    const bool has_url = FindStringValue(json, "url", url) && !url.empty() && json.size() <= kReplayMaxBytes;
    // 个别固件/通道的回显不带 job_id: 退回 subtask_id 作为任务身份; 两者都没
    // 有时无法跟踪, 宁可不武装.
    if (job_id.empty()) job_id = subtask_id;
    if (job_id.empty()) {
        Log::Write("retry: ignore project_file without job_id");
        return;
    }
    const uint64_t now = Now();

    State& st = S();
    std::lock_guard<std::mutex> lock(st.mu);
    Job& job = st.job;
    // 派发调用仍未返回, 而宿主已开始新的打印: 该回显只能来自被取代的旧任务.
    if (st.in_dispatch && st.dispatch_gen != st.generation) {
        PushRetired(st, job_id);
        Log::Write("retry: ignore echo of the superseded task job_id=%s", job_id.c_str());
        return;
    }
    if (IsRetired(st, job_id)) {
        Log::Write("retry: ignore project_file for retired job_id=%s", job_id.c_str());
        return;
    }
    if (job.dead && !job.job_id.empty() && job.job_id == job_id) {
        Log::Write("retry: ignore project_file for finished job_id=%s", job_id.c_str());
        return;
    }
    // 快速回放的 success 回显: 打印机已受理, 但要等 PREPARE/RUNNING 才算
    // 真正接管, 因此保留 fast_pending 并续期等待. 随后按普通回显处理 (新
    // 任务 id 会命中 continuation 分支, 保留尝试计数).
    if (job.active && !job.dead && job.fast_pending && job.dev == dev && !job.replay_id.empty() &&
        job_id == job.replay_id) {
        job.fast_ack_seen = true;
        job.fast_ack_deadline = now + static_cast<uint64_t>(bspatch::g_cfg.fast_retry_ack_ms);
        Log::Write("fast_retry: ack dev=%s job_id=%s", dev.c_str(), job_id.c_str());
    }
    if (job.active && !job.dead && job.dev == dev && !job_id.empty() && job.job_id == job_id) {
        // 同一任务的重复回显 (宿主发出的命令与打印机的 result 回执):
        // 保留尝试计数与进度标志, 防止重试循环重置自身.
        job.channel = channel;
        if (has_url) job.replay_json = json;
        Log::Write("retry: re-armed dev=%s channel=%s job_id=%s attempt=%d (attempt kept)", dev.c_str(),
                   channel.c_str(), job_id.c_str(), job.attempt);
        return;
    }
    // 插件为每次 start_print 生成新的任务 id: 我们发出重试后收到的回显携带
    // 新 id, 与旧任务同属一个重试循环. 槽位内的尝试计数、PREPARE 时间与已
    // 排队的重试都保留: 新任务的 PREPARE 可能先于回显到达.
    const bool continuation = job.active && !job.dead && job.dev == dev && job.expecting;
    if (continuation) {
        const std::string old_id = job.job_id;
        PushRetired(st, old_id);
        job.job_id = job_id;
        job.channel = channel;
        if (has_url) job.replay_json = json;
        if (job.prepare_ms == 0 && !job.saw_running) {
            job.awaiting_prepare_ms = now;
            job.prepare_percent_seen = -1;
        }
        Log::Write("retry: redispatched dev=%s channel=%s job_id=%s->%s attempt=%d/%d", dev.c_str(),
                   channel.c_str(), old_id.c_str(), job_id.c_str(), job.attempt, bspatch::g_cfg.retry_max);
        return;
    }
    PushRetired(st, job.job_id);
    job = Job{};
    job.active = true;
    job.dev = dev;
    job.channel = channel;
    job.job_id = job_id;
    job.token = ++st.next_token;
    if (has_url) job.replay_json = json;
    Log::Write("retry: armed dev=%s channel=%s job_id=%s subtask_id=%s", dev.c_str(), channel.c_str(),
               job_id.c_str(), subtask_id.c_str());
}

void OnOutboundInner(void* agent, const char* channel, const std::string& dev, const std::string& json, int qos,
                     int flag) {
    (void)qos;
    (void)flag;
    if (!bspatch::g_cfg.auto_retry) LogDisabledOnce();
    const std::string ch = channel ? channel : "?";
    std::string command;
    if (!FindStringValue(json, "command", command) || command != "project_file") {
        // host 发出的 stop 表明用户有意取消: 绝不要重放该任务.
        if (!HasCommandDeep(json, "stop")) return;
        std::lock_guard<std::mutex> lock(S().mu);
        Job& job = S().job;
        if (!job.active || job.dead || job.dev != dev) return;
        job.cancelled = true;
        Log::Write("retry: host stop observed dev=%s", dev.c_str());
        return;
    }
    if (!bspatch::g_cfg.auto_retry) return;
    Arm(agent, ch, dev, json);
}

bool IsStartKind(const std::string& kind);

void OnInboundInner(void* agent, const char* channel, const std::string& dev, const std::string& json) {
    if (!bspatch::g_cfg.auto_retry) {
        LogDisabledOnce();
        return;
    }
    const std::string ch = channel ? channel : "?";
    const uint64_t now = Now();

    std::string command;
    std::string result;
    if (FindStringValue(json, "command", command) && command == "project_file" &&
        FindStringValue(json, "result", result) && result == "success") {
        // 云端路径永远看不到 host 自身的命令: 插件在内部构造并发送它, 因此
        // 打印机的回显是唯一可用的任务标识来源.
        Arm(agent, ch, dev, json);
        return;
    }

    // 快速回放被打印机拒绝: 立即回退到插件路径, 而不是等 ack 超时.
    if (FindStringValue(json, "command", command) && command == "project_file" &&
        FindStringValue(json, "result", result) && result != "success") {
        std::lock_guard<std::mutex> lock(S().mu);
        Job& job = S().job;
        std::string rejected_id;
        const bool has_rejected_id = FindStringValue(json, "job_id", rejected_id);
        if (job.active && !job.dead && job.dev == dev && job.fast_pending && job.fast_tried &&
            (!has_rejected_id || rejected_id == job.replay_id)) {
            job.fast_pending = false;
            job.replay_id.clear();
            job.fast_ack_deadline = 0;
            job.fast_ack_seen = false;
            // 保持 expecting: 下一 tick 插件重发产生的全新 id 仍命中 continuation.
            job.expecting = true;
            job.awaiting_prepare_ms = 0;
            job.prepare_ms = 0;
            job.prepare_percent_seen = -1;
            job.saw_running = false;
            job.fast_tried = true;
            job.retry_at = now;
            Log::Write("fast_retry: fallback dev=%s reason=rejected result=%s", dev.c_str(), result.c_str());
            return;
        }
    }

    std::lock_guard<std::mutex> lock(S().mu);
    State& st = S();
    Job& job = st.job;
    if (!job.active || job.dead) return;
    // 单个活动槽位: 只有拥有该任务的设备才能推进它.
    if (job.dev != dev) return;

    std::string gcode_state;
    const bool has_state = FindStringValue(json, "gcode_state", gcode_state);
    int print_error = 0;
    const bool has_error = FindIntValue(json, "print_error", print_error);
    int progress = 0;
    const bool has_progress = FindIntValue(json, "progress", progress);
    int prepare_percent = 0;
    const bool has_prepare_percent = FindIntValue(json, "gcode_file_prepare_percent", prepare_percent);

    if (has_state && gcode_state == "PREPARE" && job.prepare_ms == 0) {
        job.prepare_ms = now;
        job.awaiting_prepare_ms = 0;
        Log::Write("retry: prepare dev=%s attempt=%d", dev.c_str(), job.attempt);
        // PREPARE 才是打印机真正接管快速回放的标志 (可能先于 success 回显到达).
        if (job.fast_pending) {
            job.fast_pending = false;
            job.fast_ack_deadline = 0;
            job.fast_ack_seen = false;
            Log::Write("fast_retry: accepted dev=%s job_id=%s", dev.c_str(),
                       job.replay_id.empty() ? job.job_id.c_str() : job.replay_id.c_str());
            job.replay_id.clear();
        }
        if (job.attempt > 0) NotifyPreparing(job.attempt, bspatch::g_cfg.retry_max);
    }
    // 仍在进行中的下载 (文件在 PREPARE 内获取) 是继续等待重试任务而不是
    // 放弃的理由.
    // 打印机整包状态里始终带 gcode_file_prepare_percent (空闲时为 100, 起始为
    // 0), 只有下载百分比确实增长时才续期, 否则超时会被常驻字段永久推后.
    if (job.awaiting_prepare_ms != 0 && has_prepare_percent && prepare_percent > 0 &&
        prepare_percent < 100 && prepare_percent > job.prepare_percent_seen) {
        job.prepare_percent_seen = prepare_percent;
        job.awaiting_prepare_ms = now;
    }
    // 正在运行的任务正是用户想要的; 过期的错误码或异常的进度值绝不能让它
    // 变成重试.
    if ((has_state && gcode_state == "RUNNING") || (has_progress && progress > 0)) {
        // 重试确实已生效; 直接跳到 RUNNING 的打印机不会重复 PREPARE, 因此
        // 等待必须在此结束, 而不是视为放弃.
        job.awaiting_prepare_ms = 0;
        if (!job.saw_running) {
            job.saw_running = true;
            job.retry_at = 0;
            // 重试已确认生效: 之后经非包装入口启动的任务不应被当作本次重试
            // 的延续而继承其状态.
            job.expecting = false;
            Log::Write("retry: running dev=%s, pending retry cancelled", dev.c_str());
            if (job.fast_pending) {
                job.fast_pending = false;
                job.fast_ack_deadline = 0;
                job.fast_ack_seen = false;
                Log::Write("fast_retry: accepted dev=%s job_id=%s", dev.c_str(),
                           job.replay_id.empty() ? job.job_id.c_str() : job.replay_id.c_str());
                job.replay_id.clear();
            }
            if (job.attempt > 0) NotifyRetrySucceeded();
        }
        return;
    }
    if (has_error && print_error != 0) {
        Log::Write("retry: give up dev=%s reason=print_error=%d", dev.c_str(), print_error);
        // 已完成重试并进入 RUNNING 后的正常打印失败不再提示“重试未成功”.
        if (!job.saw_running) NotifyGaveUp(job);
        Kill(S());
        return;
    }
    if (!has_state) return;
    // 任务已有结论: 不再等待重试回显, 之后经其它入口启动的任务也不会被当作
    // 本次重试循环的延续.
    if (gcode_state == "FINISH" || gcode_state == "FAILED") {
        // 只对已观察到 PREPARE/RUNNING 的任务收尾: 迟到的旧任务 FINISH 不能
        // 解除刚发出重试的等待超时.
        if (job.prepare_ms != 0 || job.saw_running) {
            job.expecting = false;
            job.awaiting_prepare_ms = 0;
        }
        return;
    }
    // 只有普通的 IDLE 才是我们能够识别的静默丢弃: 用户要求的取消会以 FAILED
    // 或带 print_error 的形式返回 (两者都在上方终止), 因此 FINISH/FAILED
    // 不够静默, 不应据此重试.
    if (gcode_state != "IDLE") return;
    if (job.prepare_ms == 0 || job.saw_running) return;

    const uint64_t window = static_cast<uint64_t>(bspatch::g_cfg.retry_window_ms);
    if (now - job.prepare_ms > window) {
        Log::Write("retry: give up dev=%s reason=window", dev.c_str());
        Kill(S());
        return;
    }
    // push_status 每秒重复一次; 若没有这一检查, 同一次取消会在每次报告中都
    // 增加尝试计数器.
    if (job.retry_at != 0) return;

    const int max_retry = bspatch::g_cfg.retry_max;
    if (job.attempt >= max_retry || job.cancelled) {
        Log::Write("retry: give up dev=%s reason=%s attempt=%d/%d", dev.c_str(),
                   job.cancelled ? "cancelled" : "limit", job.attempt, max_retry);
        if (!job.cancelled) NotifyGaveUp(job);
        Kill(S());
        return;
    }
    // 无法重发时直接就放弃, 既不用等待也不必提示“正在自动重试”.
    if (!st.request.valid || !IsStartKind(st.request.kind)) {
        Log::Write("retry: give up dev=%s reason=no_start_request", dev.c_str());
        Kill(S());
        return;
    }
    if (st.request.params.dev_id != job.dev) {
        Log::Write("retry: ignore dev=%s reason=request_dev_mismatch req_dev=%s", dev.c_str(),
                   st.request.params.dev_id.c_str());
        PushRetired(st, job.job_id);
        job = Job{};
        return;
    }
    ++job.attempt;
    const int delay = bspatch::g_cfg.retry_delay_ms;
    job.retry_at = now + static_cast<uint64_t>(delay);
    // 下一次尝试重新给快速回放一个机会.
    job.fast_pending = false;
    job.fast_ack_deadline = 0;
    job.fast_ack_seen = false;
    job.fast_tried = false;
    job.replay_id.clear();
    Log::Write("retry: silent cancel dev=%s after_prepare=%llums print_error=none attempt=%d/%d retry_in=%dms",
               dev.c_str(), static_cast<unsigned long long>(now - job.prepare_ms), job.attempt, max_retry, delay);
    NotifyRetrying(job.attempt, max_retry);
}

// 重试调用时传给插件的回调: 直接调用插件的宿主需要它们, 我们只关心错误码.
void OnRetryUpdate(int stage, int code, std::string info) {
    if (code > 100 || code < 0) {
        try {
            Log::Write("retry: start update stage=%d code=%d %s", stage, code, bspatch::Trunc(info, 256).c_str());
        } catch (...) {
        }
    }
}

bool OnRetryCancelled() { return false; }

bool OnRetryWait(int, std::string) { return true; }

void* StartFunction(const State& st, const std::string& kind) {
    if (kind == "bambu_network_start_print") return st.start_print.load();
    if (kind == "bambu_network_start_local_print") return st.start_local_print.load();
    if (kind == "bambu_network_start_local_print_with_record") return st.start_local_print_with_record.load();
    return nullptr;
}

bool IsStartKind(const std::string& kind) {
    return kind == "bambu_network_start_print" || kind == "bambu_network_start_local_print" ||
           kind == "bambu_network_start_local_print_with_record";
}

int InvokeStart(const std::string& kind, void* fn, void* agent, bbl::PrintParams params) {
    bbl::OnUpdateStatusFn update = &OnRetryUpdate;
    bbl::WasCancelledFn cancel = &OnRetryCancelled;
    if (kind == "bambu_network_start_local_print") {
        auto real = reinterpret_cast<Retry::StartLocalPrintFn>(fn);
        return real(agent, std::move(params), update, cancel);
    }
    bbl::OnWaitFn wait = &OnRetryWait;
    auto real = reinterpret_cast<Retry::StartPrintFn>(fn);
    return real(agent, std::move(params), update, cancel, wait);
}

typedef int (*SendMsgFn)(void*, std::string, std::string, int, int);

struct Dispatch {
    std::string dev;
    std::string channel;
    std::string kind;
    std::string job_id;
    void* agent = nullptr;
    void* fn = nullptr;
    bbl::PrintParams params;
    int attempt = 0;
    uint64_t token = 0;
    // 快速回放: 直接调用插件的原始 send 导出重发缓存的 project_file.
    bool fast = false;
    std::string replay;
};

void TickInner() {
    if (!bspatch::g_cfg.auto_retry) return;
    const uint64_t now = Now();
    State& st = S();
    Dispatch d;
    {
        std::lock_guard<std::mutex> lock(st.mu);
        Job& job = st.job;
        if (!job.active || job.dead) return;
        // 快速回放已发出, 等待打印机回显或拒绝: 必须在等待 PREPARE 的超时
        // 检查之前处理, 否则会被误判为任务已被吞掉.
        if (job.fast_pending) {
            if (now < job.fast_ack_deadline) return;
            const char* reason = job.fast_ack_seen ? "no_prepare" : "no_ack";
            job.fast_pending = false;
            job.fast_ack_deadline = 0;
            job.fast_ack_seen = false;
            job.fast_tried = true;
            // 保持 expecting: 下一 tick 插件重发产生的全新 id 仍命中 continuation.
            job.expecting = true;
            job.awaiting_prepare_ms = 0;
            job.prepare_ms = 0;
            job.prepare_percent_seen = -1;
            job.saw_running = false;
            job.replay_id.clear();
            job.retry_at = now;
            Log::Write("fast_retry: fallback dev=%s reason=%s attempt=%d/%d", job.dev.c_str(), reason, job.attempt,
                       bspatch::g_cfg.retry_max);
        }
        // 吞掉重试任务的打印机永远不会报告 PREPARE; 若没有这一检查, 任务会
        // 半死不活地一直待到时间窗口过期.
        const uint64_t prepare_timeout = static_cast<uint64_t>(bspatch::g_cfg.retry_prepare_timeout_ms);
        if (job.awaiting_prepare_ms != 0) {
            if (now - job.awaiting_prepare_ms < prepare_timeout) return;
            Log::Write("retry: give up dev=%s reason=no_prepare_after_dispatch", job.dev.c_str());
            NotifyGaveUp(job);
            Kill(st);
            return;
        }
        if (job.retry_at == 0 || now < job.retry_at) return;
        if (job.cancelled) {
            Log::Write("retry: give up dev=%s reason=cancelled", job.dev.c_str());
            Kill(st);
            return;
        }
        if (!st.request.valid || !IsStartKind(st.request.kind)) {
            Log::Write("retry: give up dev=%s reason=no_start_request", job.dev.c_str());
            NotifyGaveUp(job);
            Kill(st);
            return;
        }
        if (st.request.params.dev_id != job.dev) {
            // 另一个打印请求覆盖了捕获槽位, 不能把它下发到当前任务所属设备.
            // 只作废槽位: 那个请求仍属于另一台设备的有效打印.
            Log::Write("retry: ignore dev=%s reason=request_dev_mismatch req_dev=%s", job.dev.c_str(),
                       st.request.params.dev_id.c_str());
            PushRetired(st, job.job_id);
            job = Job{};
            return;
        }
        void* start_fn = StartFunction(st, st.request.kind);
        if (!start_fn) {
            Log::Write("retry: give up dev=%s reason=no_start_fn kind=%s", job.dev.c_str(),
                       st.request.kind.c_str());
            NotifyGaveUp(job);
            Kill(st);
            return;
        }
        // 快速回放: 复用打印机已回显的 project_file, 跳过插件的重新上传.
        bool fast = false;
        std::string replay;
        std::string fast_channel;
        void* send_fn = nullptr;
        uint64_t replay_id = 0;
        if (bspatch::g_cfg.fast_retry && !job.fast_tried && !job.replay_json.empty()) {
            // 按宿主实际调用入口选通道, 不受双通道回显的到达顺序影响.
            if (st.request.kind == "bambu_network_start_local_print" ||
                st.request.kind == "bambu_network_start_local_print_with_record") {
                send_fn = st.send_to_printer.load();
                fast_channel = "local";
            } else if (st.request.kind == "bambu_network_start_print") {
                send_fn = st.send_message.load();
                fast_channel = "cloud";
            }
            if (send_fn) {
                replay_id = NextReplayId(st, job.job_id);
                const uint64_t seq = 900000ull + ++st.next_seq;
                const uint64_t timestamp = static_cast<uint64_t>(time(nullptr));
                if (BuildReplay(job.replay_json, replay_id, seq, timestamp, replay)) {
                    fast = true;
                } else {
                    job.fast_tried = true;
                    Log::Write("fast_retry: fallback dev=%s reason=bad_payload attempt=%d/%d", job.dev.c_str(),
                               job.attempt, bspatch::g_cfg.retry_max);
                }
            }
        }
        d.agent = st.request.agent;
        d.dev = job.dev;
        d.channel = fast ? fast_channel : job.channel;
        d.attempt = job.attempt;
        d.token = job.token;
        d.job_id = job.job_id;
        if (fast) {
            d.fast = true;
            d.fn = send_fn;
            d.replay = std::move(replay);
            job.replay_id = std::to_string(replay_id);
            RememberReplayId(st, replay_id);
            job.retry_at = 0;
            job.fast_tried = true;
            job.fast_pending = true;
            job.fast_ack_seen = false;
            job.fast_ack_deadline = now + static_cast<uint64_t>(bspatch::g_cfg.fast_retry_ack_ms);
            job.expecting = true;
            job.prepare_ms = 0;
            job.prepare_percent_seen = -1;
            job.saw_running = false;
            job.awaiting_prepare_ms = now;
        } else {
            d.kind = st.request.kind;
            d.fn = start_fn;
            d.params = st.request.params;
            job.replay_id.clear();
            // 在调用前重置: 调用运行期间到达的 PREPARE 绝不能随后被清除, 否则
            // 下一次静默取消将无法被察觉.
            job.retry_at = 0;
            job.expecting = true;
            job.prepare_ms = 0;
            job.prepare_percent_seen = -1;
            job.saw_running = false;
            job.awaiting_prepare_ms = now;
        }
        st.in_dispatch = true;
        st.dispatch_gen = st.generation;
    }

    int rc = -1;
    try {
        if (d.fast) {
            auto real = reinterpret_cast<SendMsgFn>(d.fn);
            rc = real(d.agent, d.dev, d.replay, 0, 0);
        } else {
            rc = InvokeStart(d.kind, d.fn, d.agent, std::move(d.params));
        }
    } catch (...) {
        rc = -1;
    }

    std::lock_guard<std::mutex> lock(st.mu);
    st.in_dispatch = false;
    Job& job = st.job;
    const int max_retry = bspatch::g_cfg.retry_max;
    if (d.fast) {
        // 调用在锁外执行; 期间接管了槽位的任务不由我们负责收尾.
        if (!job.active || job.dead || job.token != d.token) return;
        Log::Write("fast_retry: replay dev=%s channel=%s job_id=%s attempt=%d/%d rc=%d", d.dev.c_str(),
                   d.channel.c_str(), d.job_id.c_str(), d.attempt, max_retry, rc);
        if (rc != 0) {
            // 发送调用期间打印机可能已经进入 PREPARE/RUNNING: 此时回放已被
            // 接管, 不能再回退重发, 否则会重复打印.
            if (job.prepare_ms != 0 || job.saw_running) return;
            Log::Write("fast_retry: fallback dev=%s reason=send_failed rc=%d", d.dev.c_str(), rc);
            job.fast_pending = false;
            job.fast_ack_deadline = 0;
            job.fast_ack_seen = false;
            job.replay_id.clear();
            // 保持 expecting: 下一 tick 插件重发产生的全新 id 仍命中 continuation.
            job.expecting = true;
            job.awaiting_prepare_ms = 0;
            job.prepare_ms = 0;
            job.prepare_percent_seen = -1;
            job.saw_running = false;
            job.retry_at = now;
            return;
        }
        // 仅本轮快速回放仍在等待时重置等待; 调用期间收到 rejected 等回显已
        // 安排好插件回退, 不能被重新起算的 prepare 超时覆盖.
        if (job.fast_pending && job.prepare_ms == 0 && !job.saw_running) job.awaiting_prepare_ms = now;
        return;
    }
    Log::Write("retry: dispatch dev=%s channel=%s kind=%s attempt=%d/%d job_id=%s rc=%d", d.dev.c_str(),
               d.channel.c_str(), d.kind.c_str(), d.attempt, max_retry, d.job_id.c_str(), rc);
    // 调用在锁外执行; 期间接管了槽位的任务不由我们负责收尾.
    if (!job.active || job.dead || job.token != d.token) return;
    if (rc != 0) {
        Log::Write("retry: give up dev=%s reason=start_failed rc=%d", d.dev.c_str(), rc);
        NotifyGaveUp(job);
        Kill(st);
        return;
    }
    // 上传可能耗时; 调用期间若未收到 PREPARE, 从返回时刻开始计算等待超时.
    if (job.prepare_ms == 0 && !job.saw_running) job.awaiting_prepare_ms = now;
}

}  // namespace

namespace Retry {

void OnOutbound(void* agent, const char* channel, const std::string& dev, const std::string& json, int qos,
                int flag) {
    try {
        OnOutboundInner(agent, channel, dev, json, qos, flag);
    } catch (...) {
    }
}

void OnInbound(void* agent, const char* channel, const std::string& dev, const std::string& json) {
    try {
        OnInboundInner(agent, channel, dev, json);
    } catch (...) {
    }
}

void OnStartRequest(void* agent, const char* name, const bbl::PrintParams& params) {
    try {
        if (!bspatch::g_cfg.auto_retry) {
            LogDisabledOnce();
            return;
        }
        if (!name) return;
        const std::string kind = name;
        if (!IsStartKind(kind)) return;
        bbl::PrintParams copy(params);
        State& st = S();
        std::lock_guard<std::mutex> lock(st.mu);
        st.request.valid = false;
        st.request.kind = kind;
        st.request.agent = agent;
        st.request.params = std::move(copy);
        st.request.valid = true;
        // host 开始新的打印: 旧槽位彻底作废. 被替换任务的 id 进入退役表, 迟到
        // 的回显不会再武装它, 新请求也不会与旧状态混用.
        ++st.generation;
        Job& job = st.job;
        if (job.active || job.dead) {
            PushRetired(st, job.job_id);
            job = Job{};
        }
        Log::Write("retry: start request kind=%s dev=%s file=%s", kind.c_str(), params.dev_id.c_str(),
                   params.filename.c_str());
    } catch (...) {
    }
}

void OnStartResult(void* agent, const char* name, int rc) {
    try {
        if (rc >= 0 || !name) return;
        State& st = S();
        std::lock_guard<std::mutex> lock(st.mu);
        if (!st.request.valid || st.request.agent != agent || st.request.kind != name) return;
        Log::Write("retry: start failed rc=%d, captured request discarded", rc);
        st.request.valid = false;
        st.request.kind.clear();
        st.request.agent = nullptr;
        st.request.params = bbl::PrintParams{};
    } catch (...) {
    }
}

void OnAgentDestroyed(void* agent) {
    try {
        if (!agent) return;
        State& st = S();
        std::lock_guard<std::mutex> lock(st.mu);
        if (!st.request.valid || st.request.agent != agent) return;
        if (st.job.active && !st.job.dead)
            Log::Write("retry: agent destroyed, pending retry cancelled");
        Kill(st);
    } catch (...) {
    }
}

void Tick() {
    try {
        TickInner();
    } catch (...) {
    }
}

void SetStartFunction(const char* name, void* fn) {
    State& st = S();
    if (!name) return;
    if (strcmp(name, "bambu_network_start_print") == 0)
        st.start_print.store(fn);
    else if (strcmp(name, "bambu_network_start_local_print") == 0)
        st.start_local_print.store(fn);
    else if (strcmp(name, "bambu_network_start_local_print_with_record") == 0)
        st.start_local_print_with_record.store(fn);
}

void SetSendFunction(const char* name, void* fn) {
    State& st = S();
    if (!name) return;
    if (strcmp(name, "bambu_network_send_message") == 0)
        st.send_message.store(fn);
    else if (strcmp(name, "bambu_network_send_message_to_printer") == 0)
        st.send_to_printer.store(fn);
}

void SetClockForTest(uint64_t (*fn)()) { S().clock_fn.store(fn); }

}  // namespace Retry
