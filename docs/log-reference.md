# 日志判读手册

日志文件: `<log_dir>\bs_patch_<pid>.log`, 默认 `<log_dir>` 为 `%APPDATA%\BambuStudio`
(`bs_auto_retry.ini` 的 `log_dir` 项, 解析代码 `proxy/src/common.cpp` 的 `LoadConfig`).
路径引用规则: `proxy/...`, `README.md` 指本工程 `aaa/` 内文件.

写日志的位置在 `proxy/src/log.cpp`; 只有**宿主进程名命中白名单**时才会写
(`proxy/src/dllmain.cpp` 的 `WorkerBody`, `bs_auto_retry.ini` 的 `host_exe` 项). 转发 5 个 `msimg32.dll` 导出对所有进程
都生效, 但日志与自动重试只在白名单进程里做.

## 1. 文件与行格式

| 项 | 规则 | 依据 |
| --- | --- | --- |
| 文件名 | `bs_patch_<pid>.log`, 一个进程一个文件 | `log.cpp` 的 `Init` |
| 编码 | UTF-8, 无 BOM (`std::string` 原始字节 `WriteFile`) | `log.cpp` 的 `Write` |
| 换行 | `\r\n` | `log.cpp` 的 `Write` |
| 轮转 | 超过 16 MiB 时改名为 `bs_patch_<pid>.log.<GetTickCount64()>`, 然后新建 | `log.cpp` 的 `RotateLocked` |
| 单行上限 | 内容最多 8192 - 128 = 8064 字节 (`kLineMax = 8192`), 超出由格式化层截断 | `log.cpp` 的 `Write` |
| 启动早期 | 日志文件尚未建立时最多缓存 32 行, `Init` 成功后按序写入 | `log.cpp` 的 `Write` / `Init` |

行首固定两段:

```
[2026-12-16 04:36:55.028] [37668:14244] <内容>
└────── 本地时间, 毫秒 ──────┘ └ pid : 线程 id ┘
```

* 时间是**本地时间** (`GetLocalTime`), 不是 UTC; 跨时区对比需要换算.
* pid 与文件名后缀一致; tid 用于区分启动线程与插件调用线程 --
 `iat:` / `proxy loaded` / `retry: dispatch` 通常来自启动线程 (`DllMain` 中由 `CreateThread` 创建的 worker 线程,
 `dllmain.cpp`), `plugin:` / `outbound:` / `inbound-` / 其余 `retry:` 来自调用插件的线程.

## 2. 字段说明 (按前缀)

### 2.1 启动与配置

| 行样式 | 字段含义 | 依据 |
| --- | --- | --- |
| `proxy loaded: msimg32.dll exe=<名> pid=<pid> dir=<目录>` | 代理开始工作. `exe` 是宿主进程名, `dir` 是代理 DLL 所在目录, 即读取 ini 的目录 | `dllmain.cpp` |
| `config: log_inbound=1 wrap_inbound=1 log_outbound=1 log_dir=<目录>` | 实际生效的记录开关与日志目录. 判读时以这一行为准, 而非 ini 文件内容 | `dllmain.cpp` |
| `config: auto_retry=1 retry_max=7 retry_delay_ms=1000 retry_window_ms=300000 retry_prepare_timeout_ms=60000` | 自动重试参数的实际取值 (夹取后的结果) | `dllmain.cpp` |
| `config: fast_retry=1 fast_retry_ack_ms=3000 notify=1 notify_duration_ms=4000` | 快速回放与状态提示参数的实际取值 | `dllmain.cpp` |
| `BambuStudio.dll base=<地址>` | 已找到宿主镜像 | `dllmain.cpp` |
| `BambuStudio.dll not loaded after 60s, worker exits` | 60 秒内未等到 `BambuStudio.dll`: 加载本代理的进程中没有宿主镜像, 典型情况是该 DLL 被其它进程或组件加载 | `dllmain.cpp` |
| `forward: loaded msimg32_orig.dll at <路径>, 5/5 exports bound` | 转发原件加载成功. 这一行产生在 `DllMain` 中, 早于日志初始化, 由 pending 缓冲写入 | `exports.cpp` |
| `forward: cannot load <路径> (error 126), msimg32 exports return 0 until the process restarts` | `msimg32_orig.dll` 缺失或被锁: 5 个导出返回 0, 不重试, 进程重启后才会再次尝试 | `exports.cpp` |
| `forward: msimg32_orig.dll is missing export <名>` | 原件导出集合与代理期望不符 | `exports.cpp` |
| `forward: cannot determine the proxy path ...` / `forward: proxy path is longer than MAX_PATH ...` | 无法取得本 DLL 目录或路径过长, 转发不可用 | `exports.cpp` |

### 2.2 IAT hook (插件可见性)

| 行样式 | 含义 | 依据 |
| --- | --- | --- |
| `iat: hooked KERNEL32!GetProcAddress at <槽位> (original=<系统地址>, hook=<我们的地址>)` | 已在 `BambuStudio.dll` 自己的导入表里挂钩, 后续 `bambu_network_*` 解析可见 | `hooks.cpp` 的 `Install` |
| `iat: GetProcAddress slot was overwritten by the loader, hook re-armed` | 加载器恢复了槽位, 已自动重新挂钩 (预期行为, 无需处理) | `hooks.cpp` 的 `WatchdogTick` |
| `iat: slot changed by another component, hook dropped` | 槽位被第三方改写, 停止后续重挂 (此后不再出现 `plugin:` 行) | `hooks.cpp` 的 `WatchdogTick` |
| `iat: cannot parse target image, hook not installed` / `iat: KERNEL32!GetProcAddress not found in the target import table` / `iat: GetProcAddress slot is empty, hook not installed` / `iat: VirtualProtect failed (<码>), hook not installed` | 挂钩失败, 插件调用对本代理不可见 | `hooks.cpp` 的 `Install` |
| `iat hook not installed, plugin calls stay invisible` | 上述失败的汇总提示 | `dllmain.cpp` |

### 2.3 插件解析

| 行样式 | 含义 | 依据 |
| --- | --- | --- |
| `plugin: resolve <导出名> -> <真实地址> in <模块路径>, wrapper=<包装地址>` | 宿主解析了 9 个被包装导出之一; `wrapper` 落在 `msimg32.dll` (本代理) 范围内 | `hooks.cpp` 的 `WrapName` |
| `plugin: resolve <导出名> -> <真实地址> (not wrapped)` | 不在包装清单内的导出, 原样透传 | `hooks.cpp` 的 `WrapName` |
| `plugin: resolve <导出名> -> MISSING, module has no such export` | 插件中不存在该导出: 插件版本与宿主不匹配 | `hooks.cpp` 的 `WrapName` |
| `plugin: <导出名> ret=<整数>` | `start_print` / `start_local_print` / `start_local_print_with_record` 的返回值; 需要 `log_outbound=1` 才记录 | `hooks.cpp` 的 `LogStartReturn` |

被包装的 9 个导出 (`hooks.cpp` 的 `kEntries`): `set_on_local_message_fn`, `set_on_message_fn`,
`send_message_to_printer`, `send_message`, `is_server_connected`, `start_local_print`,
`start_local_print_with_record`, `start_print`, `destroy_agent`.

三个 `start_*` 导出除记录返回码外, 还负责把宿主传入的 `PrintParams` / `agent` 交给自动重试
(`Retry::OnStartRequest`), 返回负值时丢弃捕获的请求 (`Retry::OnStartResult`), 并登记插件原始地址
(`Retry::SetStartFunction`). 重试通过原始地址调用, 不经过包装函数, 因此不会被当作新的宿主请求覆盖参数.
`send_message` / `send_message_to_printer` 在包装时也登记原始地址 (`Retry::SetSendFunction`), 供快速回放
直接调用; 该调用同样绕过包装, 不出现在 `outbound:` 行中, 改由 `fast_retry:` 行记录.
`destroy_agent` 在调用原始导出前通知重试模块作废挂起状态 (`Retry::OnAgentDestroyed`).

### 2.4 出站

| 行样式 | 字段 | 依据 |
| --- | --- | --- |
| `outbound: send_message_to_printer agent=<ptr> dev=<设备> qos=<0/1> flag=<int> len=<字节数> <JSON>` | 调用前的入参原样记录; `len` 是截断前的真实长度, `<JSON>` 已按 §3 截断 | `hooks.cpp` 的 `SendThrough` |
| `outbound: send_message_to_printer dev=<设备> ret=<int>` | 同一调用的返回码; `0` 表示这条 MQTT 消息被插件接受 | `hooks.cpp` 的 `SendThrough` |
| `outbound: send_message ...` | 云端那条命令 (`MachineObject::cloud_publish_json`), 字段与上行相同 | `hooks.cpp` 的 `SendThrough` |

前一行在调用前写入, 后一行在调用后写入; 若只有前一行而无后一行, 表示调用未返回 (阻塞或崩溃).

出站包装中另有一项不写日志的动作: 把 `project_file` 与 `{"command":"stop"}` 交给自动重试
(`Retry::OnOutbound`), 该动作与 `log_outbound` 无关.

### 2.5 入站

| 行样式 | 字段 | 依据 |
| --- | --- | --- |
| `inbound: set_on_local_message_fn agent=<ptr> fn=<ptr>` | 宿主注册本地报文回调 (每次注册一行; `fn=0000000000000000` 表示传空) | `hooks.cpp` |
| `inbound: set_on_message_fn agent=<ptr> fn=<ptr>` | 同上, 云端报文回调 | `hooks.cpp` |
| `inbound: unregister (empty std::function)` | 宿主用空 `std::function` 取消注册 (关窗, 切设备时常见) | `hooks.cpp` |
| `inbound: set_on_message_fn registration failed, rc=<码>` / `inbound: set_on_local_message_fn registration failed, rc=<码>` | 插件拒绝注册包装后的回调, 该通道的入站记录与自动重试观测不可用 | `hooks.cpp` |
| `inbound-local dev=<设备> len=<字节数> <JSON>` | 打印机经本地 MQTT 推来的报文 | `hooks.cpp` |
| `inbound-cloud dev=<设备> len=<字节数> <JSON>` | 云端推来的报文 | 同上 (`channel="cloud"`) |
| `[rate-limited] inbound-local dev=... len=... <JSON>` | 被抽样限流的常规推送 (见 §3), 内容仍然真实, 只是不一定每帧都有 | `hooks.cpp` |
| `state: is_server_connected -> true` | 只在 `false -> true` 翻转时记一行; `true -> false` 不记 | `hooks.cpp` 的 `W_is_server_connected` |
| `WARN inbound_stall 45s: no local message since set_on_local_message_fn while server connected` | 已注册本地回调, 服务端已连接, 但 45 秒没有任何本地报文 | `hooks.cpp` |

### 2.6 自动重试 (`retry:` / `fast_retry:` 前缀)

这些行与 `log_inbound` / `log_outbound` **无关**, 默认就写. 判据见
[analysis.md](analysis.md) §4.

| 行样式 | 含义 | 依据 |
| --- | --- | --- |
| `retry: start request kind=<导出名> dev=<设备> file=<文件名>` | 宿主调用了打印入口, 已捕获 `PrintParams` | `retry.cpp` 的 `OnStartRequest` |
| `retry: armed dev=<设备> channel=<cloud\|local> job_id=<id> subtask_id=<id>` | 收到 `project_file` 成功回显, 开始观察该任务 | `retry.cpp` 的 `Arm` |
| `retry: re-armed dev=... channel=... job_id=<id> attempt=<n> (attempt kept)` | 同一任务的重复回显 (宿主命令与打印机回执各一次); 保留尝试计数与进度标志 | `retry.cpp` 的 `Arm` |
| `retry: redispatched dev=<设备> channel=<通道> job_id=<旧id>-><新id> attempt=<n>/<max>` | 重新下发后插件生成的新任务回显; 视为同一重试循环的延续, 尝试计数保留 | `retry.cpp` 的 `Arm` |
| `retry: ignore project_file for retired job_id=<id>` | 该 id 是已退役的旧任务号, 不再武装 | `retry.cpp` 的 `Arm` |
| `retry: ignore project_file for finished job_id=<id>` | 该任务已放弃或结束, 迟到的同 id 回显不再武装 | `retry.cpp` 的 `Arm` |
| `retry: ignore project_file without job_id` | 回显既无 `job_id` 也无 `subtask_id`, 无法识别任务身份, 不武装 | `retry.cpp` 的 `Arm` |
| `retry: ignore echo of the superseded task job_id=<id>` | 重试调用仍在进行时宿主已开始新打印, 此时到达的回显属于被取代的旧任务, 直接退役 | `retry.cpp` 的 `Arm` |
| `retry: prepare dev=<设备> attempt=<n>` | 打印机进入 `PREPARE`, 判定窗口开始计时; 重试后的 `PREPARE` 同时解除等待超时 | `retry.cpp` 的 `OnInboundInner` |
| `retry: running dev=<设备>, pending retry cancelled` | 观测到 `RUNNING` 或打印进度 `progress > 0`: 本次作业不再重发 | `retry.cpp` 的 `OnInboundInner` |
| `retry: silent cancel dev=... after_prepare=<ms>ms print_error=none attempt=<n>/<max> retry_in=<ms>ms` | 判定静默取消, `retry_in` 之后重新下发 | `retry.cpp` 的 `OnInboundInner` |
| `retry: host stop observed dev=<设备>` | 宿主发出 `{"command":"stop"}` (用户取消打印), 本次作业不再重发 | `retry.cpp` 的 `OnOutboundInner` |
| `retry: dispatch dev=... channel=... kind=<导出名> attempt=<n>/<max> job_id=<id> rc=<int>` | 已调用插件原始入口重新下发; `rc` 是插件返回值, 0 表示被接受 | `retry.cpp` 的 `TickInner` |
| `fast_retry: replay dev=<设备> channel=<cloud\|local> job_id=<旧id> attempt=<n>/<max> rc=<int>` | 已调用插件原始 `send_message` / `send_message_to_printer` 回放改写后的 `project_file`; `rc` 非零表示发送失败, 将回退插件入口 | `retry.cpp` 的 `TickInner` |
| `fast_retry: ack dev=<设备> job_id=<新id>` | 收到与本次回放新 id 匹配的 `project_file` `result:"success"` 回显; 仅代表打印机受理, 继续等待 `PREPARE` / `RUNNING` 并重新计算 `fast_retry_ack_ms` | `retry.cpp` 的 `Arm` |
| `fast_retry: accepted dev=<设备> job_id=<id>` | 快速回放后观察到 `PREPARE` 或 `RUNNING`, 打印机已真正接管 | `retry.cpp` 的 `OnInboundInner` |
| `fast_retry: fallback dev=<设备> reason=<no_ack\|no_prepare\|rejected\|send_failed\|bad_payload> attempt=<n>/<max>` (部分原因带 `result=` / `rc=`) | 快速回放未被接管或无法构造, 自动回退到插件原始打印入口 (`no_ack` / `no_prepare` / `bad_payload` 在同一 tick 内继续调用, `rejected` / `send_failed` 在下一 tick); 不额外消耗重试次数 | `retry.cpp` 的 `TickInner` / `OnInboundInner` |
| `retry: start update stage=<阶段> code=<码> <文本>` | 重试调用期间插件经回调报告了错误 (`code > 100` 或 `< 0`) | `retry.cpp` 的 `OnRetryUpdate` |
| `retry: start failed rc=<码>, captured request discarded` | 宿主打印入口返回负值, 丢弃捕获的请求; 之后即使收到回显也不会自动重发 | `retry.cpp` 的 `OnStartResult` |
| `retry: agent destroyed, pending retry cancelled` | 插件销毁 agent 时仍有挂起的重试, 已作废 | `retry.cpp` 的 `OnAgentDestroyed` |
| `retry: ignore dev=<设备> reason=request_dev_mismatch req_dev=<设备>` | 捕获的请求属于另一台设备; 只作废当前任务槽位, 保留那个请求 | `retry.cpp` 的 `TickInner` |
| `retry: give up dev=... reason=<print_error\|window\|limit\|cancelled\|no_prepare_after_dispatch\|no_start_request\|no_start_fn\|start_failed>` | 本次作业不再重发, 原因见 `reason` | `retry.cpp` |
| `retry: disabled by config` | `auto_retry=0`, 功能关闭 (只记录一次) | `retry.cpp` 的 `LogDisabledOnce` |

`reason` 取值说明:

* `print_error=<码>` -- 打印机报告了非零 `print_error`, 不是静默取消;
* `window` -- 退回 `IDLE` 距 `PREPARE` 超过 `retry_window_ms`;
* `limit` -- 已用完 `retry_max` 次;
* `cancelled` -- 已判定静默取消并排队重试后, 宿主发出 `stop`;
* `no_prepare_after_dispatch` -- 重新下发后等待 `retry_prepare_timeout_ms` 仍无 `PREPARE`
 (下载百分比 `gcode_file_prepare_percent` 增长时刷新计时, 常驻的 0/100 不刷新);
* `no_start_request` -- 没有可用于重发的宿主请求 (例如宿主已报告发送失败, 或请求被新打印覆盖);
* `no_start_fn` -- 防御性分支: 导出的原始地址缺失. 正常路径下导出缺失会由 `plugin: resolve ... MISSING` 体现, 宿主不会调用包装函数;
* `start_failed rc=<码>` -- 重试调用插件入口返回非零.

`fast_retry: fallback` 的 `reason` 取值:

* `no_ack` -- 回放发出后 `fast_retry_ack_ms` 内既无成功回显也无 `PREPARE` / `RUNNING`;
* `no_prepare` -- 收到成功回显并重新计时后仍无 `PREPARE` / `RUNNING` (打印机可能对已取消任务回 `success` 却不准备);
* `rejected result=<值>` -- 打印机回显 `project_file` 且结果不是 `success`;
* `send_failed rc=<码>` -- 插件发送导出返回非零;
* `bad_payload` -- 缓存的回显结构不合法 (如 `print` 不是对象), 无法构造回放载荷; 不含 `url` 或超过 64KB 的回显不会进入缓存, 直接走插件入口.

一次静默取消后快速回放成功的典型行序:

```
retry: start request kind=bambu_network_start_local_print dev=<dev> file=a.3mf
retry: armed dev=<dev> channel=local job_id=313826188 subtask_id=313826188
retry: prepare dev=<dev> attempt=0
retry: silent cancel dev=<dev> after_prepare=6765ms print_error=none attempt=1/7 retry_in=1000ms
fast_retry: replay dev=<dev> channel=local job_id=313826188 attempt=1/7 rc=0
fast_retry: ack dev=<dev> job_id=900000001
retry: redispatched dev=<dev> channel=local job_id=313826188->900000001 attempt=1/7
retry: prepare dev=<dev> attempt=1
fast_retry: accepted dev=<dev> job_id=900000001
retry: running dev=<dev>, pending retry cancelled
```

快速回放未被接管, 回退插件重新下发:

```
fast_retry: replay dev=<dev> channel=cloud job_id=308610201 attempt=1/7 rc=0
fast_retry: fallback dev=<dev> reason=no_ack attempt=1/7
retry: dispatch dev=<dev> channel=cloud kind=bambu_network_start_print attempt=1/7 job_id=308610201 rc=0
retry: redispatched dev=<dev> channel=cloud job_id=308610201->308611308 attempt=1/7
```

回退后插件重发仍未接管:

```
retry: dispatch dev=<dev> channel=cloud kind=bambu_network_start_print attempt=1/7 job_id=308610201 rc=0
retry: give up dev=<dev> reason=no_prepare_after_dispatch
```

状态提示 (右下角浮层) 不写入日志; 其触发节点与文案见 [analysis.md](analysis.md) §4.1.

(字段与文案由 `proxy/test/retry_test.cpp` 逐串断言.)

### 2.7 告警

| 行样式 | 含义 | 依据 |
| --- | --- | --- |
| `WARN: inbound callback capture failed, inbound logging disabled` | 拷贝宿主 `std::function` 失败; 入站记录永久关闭, 出站与返回码仍正常 | `hooks.cpp` |
| `WARN: cannot build the inbound wrapper, registering the raw callback` | 构造包装失败, 回退为原样注册 (无入站内容, 自动重试也失效) | `hooks.cpp` |
| `WARN: host message callback threw, message dropped` | 宿主回调抛出异常, 本代理捕获该异常并丢弃该消息 | `hooks.cpp` |
| `inbound: set_on_local_message_fn registration failed, rc=<n>` | 注册失败, `rc` 是插件返回码 | `hooks.cpp` |
| `WARN: cannot make the IAT slot writable (...)` / `WARN: cannot restore IAT slot protection (...)` | IAT 槽改写失败; 后者表示槽位保持可写, 但改写已生效 | `hooks.cpp` |
| `worker: unexpected exception, thread stops` | 启动线程异常退出 (hook 与自动重试均无后续输出) | `dllmain.cpp` |

## 3. 截断与抽样规则

以下规则表明, 日志中未出现某条报文并不等于该报文未发生:

1. **报文正文截断**: `bspatch::Trunc(json, 4096)`, 超出部分换成 `...(truncated)` (`common.cpp`;
 调用点 `hooks.cpp`). `len=` 字段始终是**截断前**的真实长度.
2. **单行上限**: 内容最多 8064 字节 (`log.cpp` 将缓冲上限设为 `kLineMax - 128`),
 加上行首前缀后仍低于 8192.
3. **两级抽样** (`hooks.cpp`):
 * 报文里出现 `"command"` / `"result"` / `"gcode_state"` / `"print_error"` / `"mc_print_error"` /
 `"upgrade_state"` / `"hms"` / `"ams_status"` 之一 -> 视为状态变化, 记录;
 同一设备同一报文 1 秒内只记第一条.
 * 其余 (只有 `print` / `ams` 的常规 `push_status`) -> 每设备每 2 秒最多 1 条,
 行首加 `[rate-limited]`.
4. **去重槽位按类别设置**: `Log::Seen` 只与同类别上一条比较 (`log.cpp`),
 并非每种报文各占一个槽位. 两个不同设备交替刷新同一类别时可能互相覆盖.
5. `log_inbound=0` / `log_outbound=0` / `wrap_inbound=0` 会关闭对应行 (`hooks.cpp`);
 `wrap_inbound=0` 时只剩注册事件, 没有报文正文, `WARN inbound_stall 45s` 断流告警也随之关闭. 需要注意, `log_outbound=0` 同时会关闭
 `plugin: <导出名> ret=<码>` 这一行 (`hooks.cpp` 的 `LogStartReturn`), 而它是判读发送成败最直接的依据,
 排查时应保持开启.
6. **记录开关不影响自动重试**: 当 `auto_retry=1` 时, 入站包装在 `log_inbound=0` 或 `wrap_inbound=0`
 下依然会安装 (`hooks.cpp`), 只是不写报文行; 出站同理. 若 `auto_retry=0` 且记录关闭, 则不安装包装,
 直接转发宿主原始回调.

## 4. 正常启动的日志形态

下面按当前日志格式给出示意输出 (字段与源码一致, 地址和耗时仅作占位):

```
proxy loaded: msimg32.dll exe=bambu-studio.exe pid=<pid> dir=...
config: log_inbound=1 wrap_inbound=1 log_outbound=1 log_dir=...
config: auto_retry=1 retry_max=7 retry_delay_ms=1000 retry_window_ms=300000 retry_prepare_timeout_ms=60000
config: fast_retry=1 fast_retry_ack_ms=3000 notify=1 notify_duration_ms=4000
BambuStudio.dll base=00007FFDE3330000
iat: hooked KERNEL32!GetProcAddress at ... (original=..., hook=...)
plugin: resolve bambu_network_start_local_print -> ... in ...\plugins\bambu_networking.dll, wrapper=...
... (其余 7 个被包装导出, 以及其它导出的 `(not wrapped)`)
```

`forward: loaded msimg32_orig.dll at ..., 5/5 exports bound` 排在最前面 -- 它产生在 `DllMain` 中,
早于日志初始化, 由 pending 缓冲写入.

实际使用时 `exe=` 应为 `bambu-studio.exe`, 否则表明该日志不属于 Studio 进程.

顺序固定: 转发加载 -> 配置 -> 镜像基址 -> IAT hook -> 插件解析.

## 5. 判读表

| 症状 | 日志中可见内容 | 含义 | 处理建议 |
| --- | --- | --- | --- |
| 没有 `bs_patch_*.log` 文件 | 空目录 | 代理未被加载 (杀软隔离或目录被清理) | 重新安装 `msimg32.dll` 与 `msimg32_orig.dll`; 确认 `C:\Program Files\Bambu Studio\msimg32.dll` 存在 |
| 有日志, 但 `proxy loaded: exe=` 不是 `bambu-studio.exe` | `exe=` 为其它名称 | 该日志来自受代理影响的其它进程 | 查找 `exe=bambu-studio.exe` 的那份 (同一目录下按 pid 区分) |
| `BambuStudio.dll not loaded after 60s` | 该行存在 | 同上: 进程中没有宿主镜像 | 忽略该日志 |
| `forward: cannot load ... (error 126)` | 该行存在 | `msimg32_orig.dll` 缺失或被锁, 5 个导出返回 0 | 补齐原件; 该文件须与 `msimg32.dll` 同目录, 且为 `System32\msimg32.dll` 的副本 |
| 打印机面板显示打印取消, 切片软件任务显示 `N/A` | `plugin: ... ret=0`, `inbound-*` 中 `"gcode_state"` 从 `PREPARE` 回到 `IDLE`, 无 `print_error`, 随后出现 `retry: silent cancel` 与 `fast_retry: replay` / `retry: dispatch` | 打印机在准备阶段自行丢弃作业, 自动重试已介入 | 查看各行 `retry:` / `fast_retry:` 记录; `retry: give up reason=...` 表示本次重试未成功 |
| 反复出现 `fast_retry: fallback ...` | `reason=no_ack` / `no_prepare` / `rejected` / `send_failed` | 快速回放未被打印机接管, 已自动回退插件重新上传下发 | 可设 `fast_retry=0` 跳过回放; 回退后延迟仍明显低于旧流程 |
| 同上, 但只有 `retry: give up reason=limit` | 连续 `retry_max` 次均被丢弃 | 打印机侧持续拒绝, 重新下发无效 | 检查打印机侧状态与多色系统; 可临时调大 `retry_max` 观察 |
| 同上, 但 `retry: give up reason=no_prepare_after_dispatch` | 重新下发后超时无 `PREPARE` | 插件返回 0 但打印机未接管新任务 | 调大 `retry_prepare_timeout_ms` 排除慢速下载; 仍失败则检查打印机侧 |
| 下发打印后无弹窗, 打印机面板无响应 | `plugin: ... ret=0`, 此后从未出现 `"gcode_state":"PREPARE"`, 也没有 `retry:` 行 | 命令未到达打印机 (或云端仍在上送文件) | 检查打印机侧与网络; 自动重试按设计不介入该情形 |
| 下发打印后弹出 "Failed to send the print job" | `plugin: bambu_network_start_local_print ret=-4030` (或其它负值) | MQTT 发布失败 | 检查局域网连通性, 访问码与网段 |
| 弹出 "Failed to upload file to ftp" | `ret=-4020` | FTP 阶段失败 | 检查打印机存储, SD 卡与网络 |
| 发送过程阻塞 | 有 `outbound:` 首行, 无对应的 `dev=... ret=` 次行 | 插件调用未返回 | 抓取该时刻的线程栈 |
| 设备页状态长期不刷新 | 没有 `inbound-local`, 可能有 `WARN inbound_stall 45s` | 本地 MQTT 通道无消息 | 检查打印机网络; `wrap_inbound=0` 时看不到报文属预期 |
| 完全没有 `plugin:` 行 | 无 `plugin: resolve` | IAT hook 未安装, 或插件从未被加载 | 查看 `iat:` 开头的失败行; 确认 `%APPDATA%\BambuStudio\plugins\bambu_networking.dll` 存在 |
| `plugin: resolve ... MISSING` | 该行存在于 9 个目标之一 | 插件版本与宿主版本不匹配 | 让 Studio 重新下载或更新网络插件 |
| `iat: slot changed by another component, hook dropped` | 该行存在, 之后无 `plugin:` | 第三方组件也在修改同一槽位, 本代理已停止挂钩 | 关闭其它注入类工具后重启 |
| `WARN: inbound callback capture failed` | 该行存在 | 入站内容不可见, 自动重试也失效 (出站与返回码仍可用) | 设置 `auto_retry=0` 以停止包装回调; 仅关闭 `wrap_inbound` 只关闭入站日志 |
| 日志中 `len=` 明显大于 4096 | 行尾有 `...(truncated)` | 报文被截断, 属预期行为 | 需要完整报文时采用插件侧手段抓取, 本日志无法提供 |

## 6. 截取必要行后反馈

日志中包含设备序列号 (`dev=`), 局域网地址, 任务名与文件路径, 不应整份提供. 按以下顺序截取三段即可定位:

1. 启动段: `proxy loaded`, 两条 `config:`, `iat: hooked`, 若干 `plugin: resolve ... wrapper=` (确认 `start_print` 等入口被包装).
2. 复现段: 操作前后 30 秒内的 `outbound:` (两行一对), `plugin: ... ret=` 与全部 `retry:` / `fast_retry:` 行.
3. 结果段: 之后 30 秒内 `inbound-local` / `inbound-cloud` 里带 `gcode_state` / `print_error` / `hms` /
 `ams_status` 的行, 以及所有 `WARN`.

PowerShell (Windows PowerShell 5.1 需要 `-Encoding utf8`, 否则中文路径会乱码; PowerShell 7 默认 UTF-8):

```powershell
# 1) 只挑关键行, 最多 200 行, 每行截到 300 字符
Select-String -Path "$env:APPDATA\BambuStudio\bs_patch_*.log" -Encoding utf8 `
  -Pattern 'proxy loaded|config:|forward: |iat: |plugin: |outbound:|retry: |fast_retry: |state: |WARN' |
  Select-Object -Last 200 |
  ForEach-Object { $_.Line.Substring(0, [Math]::Min(300, $_.Line.Length)) }

# 2) 只看某一次发送前后: 先定位那一行, 再取窗口
$f = Get-ChildItem "$env:APPDATA\BambuStudio\bs_patch_*.log" |
  Sort-Object LastWriteTime | Select-Object -Last 1
$n = (Select-String -Path $f.FullName -Encoding utf8 -Pattern 'retry: armed' |
  Select-Object -Last 1).LineNumber
Get-Content $f.FullName -Encoding utf8 | Select-Object -Skip ([Math]::Max(0, $n - 3)) -First 40

# 3) 只看入站里真正变状态的那几行
Select-String -Path "$env:APPDATA\BambuStudio\bs_patch_*.log" -Encoding utf8 `
  -Pattern 'inbound-(local|cloud).*("gcode_state"|"print_error"|"hms"|"ams_status")' |
  Select-Object -Last 40 | ForEach-Object { $_.Line }
```

人工筛选时的优先级 (从高到低): `retry:` -> `plugin: ... ret=` -> `outbound:` -> `inbound-*` 的状态字段 ->
`plugin: resolve ... wrapper=` -> `config:`. 前四项用于判定发送是否成功, 打印机如何响应以及是否发生重发,
后两项用于确认代理已加载并捕获打印入口.

提供日志前建议先做一次替换: 将 `dev=<序列号>` 改为 `dev=<dev>`, 并将报文中的 IP, 文件名, `access_code`
等字段置空. 本代理不判断报文内容, 无法自动完成脱敏.
