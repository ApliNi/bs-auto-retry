# 根因分析: 静默取消与失败自动重试

对象: Bambu Studio `02.09.02.62` (Windows x64) + 第三方多色系统, 局域网与云端两种下发方式.
路径引用规则: `src/...` 指 Bambu Studio 上游源码树, `proxy/...`, `README.md` 指本工程 `aaa/` 内文件.

## 结论

1. **发送侧不检查打印机是否接管**: 打印入口 (`start_print` / `start_local_print`) 返回 `>= 0` 后, 切片软件仅记录 `print_job: send ok.` 并转入状态监控, 不再校验任务是否真正开始打印 (§1).
2. **打印机在准备阶段静默丢弃已接受的作业**: 打印机先回 `{"result":"success"}`, 进入 `PREPARE`, 数秒后退回 `IDLE`, 且不附带任何错误 (无 `print_error`, 无 `fail_reason`, 无新 HMS). 失败与成功情形的 `project_file` 载荷逐字段一致, 发送侧不存在可用于判别的差异 (§2).
3. **丢弃发生在其 "Preparing AMS" 阶段**: 退回 `IDLE` 的状态里 `stg_cur=77` (`get_stage_string(77)` = `"Preparing AMS"`). 该阶段是固件与第三方多色系统之间的总线交互, 切片软件不参与 (§2).
4. **原样重放同一条命令无效**: 已取消的 `job_id` 会被打印机视为已处理过的任务, 虽回 `result:"success"`, 但不再进入 `PREPARE`, 并附 `err_code`. 若要复用已上传文件, 回放必须改写任务标识, 让打印机视为新任务 (§3).
5. **可行的缓解**: 判定静默取消后, 优先快速回放并改写任务标识, 复用已上传文件跳过重新上传; 以 `PREPARE` / `RUNNING` 作为接管判据, 未被接管则回退到插件原始打印入口 (`start_print` / `start_local_print` / `start_local_print_with_record`), 由插件按正常流程登记新任务并下发 (§4).

## 1. 发送侧: 返回 0 不等于打印机已开始打印

```
SelectMachineDialog (打印按钮)
        │
        ▼
PrintJob::process()
        result = m_agent->start_local_print(...)      <- 局域网
               = m_agent->start_print(...)            <- 云端 (含 wait_fn)
        result <  0  -> 弹窗, 流程结束
        result >= 0  -> "print_job: send ok." -> 完成事件 -> 转入状态监控, 不再校验
        │
        ▼
bambu_networking.dll (%APPDATA%\BambuStudio\plugins\)
        局域网: FTP 上传 3mf -> MQTT publish project_file
        云端  : 上传云端 -> 插件自己登记任务并下发
        │
        ▼
打印机固件: 回 {"result":"success"} -> gcode_state = PREPARE
        ├─ -> RUNNING: 正常打印
        └─ 数秒至数十秒后自行退回 IDLE, 无 print_error / fail_reason / HMS   <- 静默取消
```

* `PrintJob.cpp` 仅在 `result < 0` 时进入失败分支; 返回值非负时不再查询打印机状态 (`PrintJob.cpp:880-893`).
* `update_fn` 错误回调只更新进度文案, 不改变 `result` (`PrintJob.cpp:561-573`).
* 云端 `start_print` 的 `-3130` (`failed to wait the ack from printer`) 也只覆盖等待打印机确认, 不覆盖 "已确认但随后被丢弃".
* 因此打印机是否接管只能从入站 `push_status` 中观察 (`gcode_state` / `print_error` / `stg_cur`).

## 2. 观测记录: 打印机在 PREPARE 阶段丢弃作业

数据来自本机切片软件日志 (`%APPDATA%\BambuStudio\log\studio_*_enc_cn.log.0`, 解密后人工核对) 与代理的 MQTT 入站记录 (云端方式, A1 固件 `01.09.00.00`); 实测中 `PREPARE` 到退回 `IDLE` 的间隔常见为 7 到 11 秒, 也出现过 87 秒的情形, 因此判定窗口默认取 300 秒:

1. 打印机回 `{"result":"success"}`, 约 2 到 5 秒后进入 `PREPARE`;
2. `gcode_file_prepare_percent` 从 `0` 稳定递增至 `100`, 说明文件已完整写入打印机;
3. 随后退回 `IDLE`, 面板显示 "打印取消", 切片软件任务名变为 `N/A`.

失败情形的入站报文里**没有** `print_error`, **没有** `fail_reason`, **没有**新增 `hms`; 后续整包 `push_status` 的 `print_error` 始终为 `0`. 状态机从 `PREPARE` 直接退回 `IDLE`, 中间没有任何错误输入.

逐字段比对失败与成功的 `project_file`:

* 相同: `ams_mapping`, `ams_mapping2`, `bed_temp`, `cfg`, `extrude_cali_flag`, `flow_cali`, `layer_inspect`, `nozzle_offset_cali`, `param`, `plate_idx`, `use_ams`, 以及第三方多色系统四个槽的状态 (都是 `state=3`);
* 不同: `job_id` / `subtask_id` / `project_id` / `task_id` / `md5` / `timestamp` (每次都不同).

同期打印机上报过一条常态 HMS `0500_0400_0001_0044` ("the firmware of AMS A does not match the printer"), 它在成功打印时同样存在: 属于常态, 不是失败的触发条件.

失败发生的具体阶段:

* 退回 `IDLE` 的那条 `push_status` 带着 `"stg_cur":77`, `get_stage_string(77)` = `"Preparing AMS"` (`src/slic3r/GUI/DeviceManager.cpp:291-292`);
* 同一时刻 `print_error` 仍为 `0`, 没有任何 `hms`, `fail_reason`.

结论: 文件已完整写入打印机, 任务已被接受, 打印机在其 "准备 AMS" 阶段中止, 且未向切片软件报告原因. 该阶段由固件与第三方多色系统在总线上完成, 切片软件既无法观测也无法参与.

## 3. 原样重放同一条命令无效, 需要新任务标识

早期验证曾手工把同一条 `project_file` 原样再发一次: 约 0.6 秒后打印机回了一条带云端签名头的报文 (`header.cert_id` / `sign_string` / `url_enc`) 并附 `"err_code":84033545`, 随后再也没有 `PREPARE`. 而由插件以新任务身份重新下发则立刻进入 `PREPARE` 并正常打印.

打印机将已取消的 `job_id` 视为已处理过的任务: 仍返回 `result:"success"`, 但不会重新准备. 因此重放不能沿用旧的 `job_id` / `task_id` / `subtask_id` / `project_id` 与 `timestamp`. 快速回放保留 `url` (已签名下载地址) 与 `md5` 等文件字段, 将上述任务标识改写为新值, 并以真正的状态转移 (`PREPARE` / `RUNNING`) 而非 `result:"success"` 判断打印机是否接管; 未被接管 (被拒、回显不成功、超时) 时回退到插件重新登记新任务. 该路径不依赖对旧命令的"原样重放".

## 4. 失败自动重试

### 4.1 机制

* **捕获请求**: 代理挂钩宿主 `GetProcAddress`, 在解析 `bambu_network_start_print` / `bambu_network_start_local_print` / `bambu_network_start_local_print_with_record` 时返回包装函数并记下插件原始地址. 宿主调用打印入口时, 包装函数把 `PrintParams` 与 `agent` 复制保存 (`print_params.h` 与上游 `bambu_networking.hpp` 布局逐字段一致).
* **观察回显**: 打印机对 `project_file` 的 `result:"success"` 回显带有 `job_id`, 以此作为被观察任务的标识. 宿主自己发出的 `project_file` (若有) 同样可武装.
* **判定静默取消**: 同时满足以下条件时进入重试循环: 该设备报告过 `PREPARE`; 之后退回**无错误的 `IDLE`** (`FAILED` / `FINISH` 不算); 期间从未出现 `RUNNING` 或打印进度 (`progress > 0`; 文件下载进度 `gcode_file_prepare_percent` 不计入); 距 `PREPARE` 不超过 `retry_window_ms`; `print_error` 为 0 或无该字段; 宿主未发送 `{"command":"stop"}`.
* **快速回放 (优先)**: 缓存打印机 `project_file` 成功回显 (含签名 `url` 与完整命令字段, 不超过 64KB). 等待 `retry_delay_ms` 后, 若 `fast_retry=1` 且有可用回显, 由 worker 线程按宿主实际调用的入口选择通道: `start_local_print*` 用 `send_message_to_printer` (本地), `start_print` 用 `send_message` (云端), 而不受双通道回显到达顺序影响. 回放载荷保留 `url` / `md5` 及板/AMS 参数, 去掉 `result` / `reason`, 把 `job_id` (数字) 以及 `task_id` / `subtask_id` / `project_id` (数字字符串) 改写为同一个新任务号 (以当前任务 id 加一并避开已退役 id, 保证跨进程不复用), 并更新 `timestamp` (Unix 秒) 与 `sequence_id`; 回显为顶层扁平结构时同样按顶层对象改写. 回放不经过插件 `start_*`, 避免重新上传 3MF.
* **接管判据与回退**: 快速回放后只有打印机进入 `PREPARE` 或 `RUNNING` 才算接管 (`fast_retry: accepted`); 与回放新 id 匹配的成功回显只记 `fast_retry: ack` 并把等待 `fast_retry_ack_ms` 重新计时, 因为打印机可能对已取消任务回 `success` 却不准备, 旧任务的迟到回显也不能冒充. 发送返回非零 (`reason=send_failed`)、回显 `result != success` 且 id 为回放新 id 或缺失 (`reason=rejected`)、无法构造载荷 (`reason=bad_payload`), 或 `fast_retry_ack_ms` 内仍无 `PREPARE` / `RUNNING` (`reason=no_ack` / `no_prepare`) 时, 回退到插件原始打印入口, 不额外消耗重试次数; 若发送返回非零前已收到 `PREPARE` / `RUNNING`, 视为已接管, 不再重发.
* **插件重新下发**: 回退时直接调用之前记下的插件原始导出, 参数为保存的 `PrintParams`, 回调为内部空实现 (`cancel` 返回 false, `wait` 返回 true). 插件据此重新登记任务, 生成新 `job_id` 并走正常下发流程 (可能再次上传 3MF). 新任务的回显携带新 id, 将其视为同一重试循环的延续: 尝试计数不被重置, 旧 id 记入退役表.
* **等待新任务接管**: 插件调用返回后最多等待 `retry_prepare_timeout_ms` 直到出现 `PREPARE`; 只有下载百分比 `gcode_file_prepare_percent` 增长时才会重新计时 (整包状态里常驻的 0/100 不延长等待). 超时仍无 `PREPARE` 则放弃 (`reason=no_prepare_after_dispatch`); 调用返回非零则放弃 (`reason=start_failed`). worker 每 200ms tick 一次, 因而实际重发延迟接近 `retry_delay_ms`.
* **状态提示**: `notify=1` 时经自绘的非激活置顶浮层提示四类状态: 检测到丢弃正在自动重试 (`n/max`), 已重新下发准备中 (`n/max`), 自动重试成功, 自动重试未成功请手动重新发送. 首次任务失败、用户取消、窗口过期、设备不匹配、新打印取代、agent 销毁不提示; 静默取消时即检查宿主请求, 不可用时直接放弃且不提示 (排队后请求才被作废的竞态仍提示未成功); 重试成功进入 `RUNNING` 后出现的打印错误不再算作“重试未成功”.
* **上限与取消**: 最多 `retry_max` 次; 达到上限 (`reason=limit`)、遇到 `print_error != 0`、宿主 `stop`、超出窗口或宿主开始新打印时结束循环.

### 4.2 配置默认值与夹取范围 (`proxy/src/common.h` 的 `Config`, `proxy/src/common.cpp` 的 `LoadConfig`)

| 项 | 默认 | 夹取范围 | 含义 |
| --- | --- | --- | --- |
| `auto_retry` | 1 | 仅字面 `0` 关闭 | 总开关 |
| `retry_max` | 7 | 0..10 | 最多重试次数, 0 表示关闭 |
| `retry_delay_ms` | 1000 | 0..60000 | 判定静默取消后至重新下发的等待时长 |
| `retry_window_ms` | 300000 | 1000..600000 | `PREPARE` 之后超过该时长才退回 `IDLE` 则不判定为静默取消 |
| `retry_prepare_timeout_ms` | 60000 | 10000..600000 | 重新下发后等待新 `PREPARE` 的时长上限 (下载百分比增长时重新计时) |
| `fast_retry` | 1 | 仅字面 `0` 关闭 | 优先快速回放已上传任务, 失败回退插件入口 |
| `fast_retry_ack_ms` | 3000 | 500..10000 | 快速回放后等待 `PREPARE` / `RUNNING` 的时长上限 |
| `notify` | 1 | 仅字面 `0` 关闭 | 显示重试状态浮层 |
| `notify_duration_ms` | 4000 | 1000..15000 | 单条浮层停留时长 |

### 4.3 与下载耗时相关

* 首次判定从 `PREPARE` 起算, 不从下发时刻起算; 文件在 `PREPARE` 阶段下载, 下载速度不影响首次判定.
* 重新下发后的等待上限为 `retry_prepare_timeout_ms`; 下载百分比 `gcode_file_prepare_percent` 增长时计时重新开始, "打印机仍在下载" 不会被误判为 "作业被丢弃", 而空闲状态里固定的百分比也不会让超时永不触发.
* 快速回放不重新上传, 因此其耗时主要是 MQTT 下发与打印机响应; 等待上限独立由 `fast_retry_ack_ms` 控制, 超时后走插件入口 (会重新上传 3MF), 不占用 `retry_prepare_timeout_ms` 的长等待.

### 4.4 边界与不覆盖的场景

* **无法**改变打印机侧的决定, 仅能提高 "最终完成打印" 的概率.
* **快速回放依赖签名 URL 与固件行为**: 回放复用 `project_file` 回显中的签名下载地址 (有效期约 1 小时), 并假定打印机把新任务号视为新任务. 实测插件每次下发还会生成新的 `model_id` / `profile_id`, 且签名 URL 路径含这两个值; 当前回放只改写任务标识, 保留文件相关字段, 若固件据此判重, 表现为回显失败或等待超时, 将自动回退到插件入口, 最坏情况只多出一次回放尝试的延迟. 回放直接经 send 导出下发, 不经过插件 `start_*` 登记, 宿主侧的任务记录可能与打印机状态不同步; 打印机进入 `RUNNING` 后重试状态机即收尾.
* **状态提示不使用系统通知**: 浮层由代理自绘 (非激活、置顶、点击隐藏), 不受 Windows 通知设置影响; 全屏独占程序或安全桌面下可能不可见, 可通过 `notify=0` 关闭.
* **用户手动取消通常不会触发重试**: 切片软件侧取消会发送 `{"command":"stop"}`; 打印机面板侧取消一般回 `gcode_state=FAILED` 与 `print_error`, 不是无错误的 `IDLE`. 若固件把面板取消也表现为无错误 `IDLE`, 当前判据无法与静默取消区分.
* **同一时刻仅观察一个任务**: 以最后一次 `project_file` 回显为观察对象, 多打印机同时下发时仅最后一条会被重试. 重试调用进行期间若宿主开始新的打印, 两个线程会并发调用同一插件实例, 可能产生未定义行为, 应避免.
* **宿主开始新打印即取消旧循环**: 新打印请求会退役并清空旧任务槽位, 迟到的旧回显被忽略; 重试调用仍在进行时到达的旧任务回显也按代数丢弃. 请求与任务设备不一致时只作废任务槽位, 保留属于另一台设备的请求 (`reason=request_dev_mismatch`).
* **宿主报告发送失败即丢弃请求**: 打印入口返回负值时不再保留可重发的请求 (即使打印机仍回显成功), 避免用户已看到失败提示后又自动打印.
* **agent 销毁即取消挂起重试**: 包装 `bambu_network_destroy_agent`, 关闭程序时不会在 agent 释放后继续调用插件.
* **已退役/已结束 id 的迟到回显被忽略**: 防止打印机延迟报文启动第二个循环. 若被取代任务的回显在派发调用返回后才到达, 仍可能被当作新任务武装, 其静默取消会以最新请求重发 (一次多余下发); 该窗口取决于网络延迟, 报文本身无法区分新旧任务.
* **重试任务进入 RUNNING/FINISH/FAILED 后不再视为延续**: 之后经其它入口启动的任务不会继承本次循环的尝试计数与状态.
* **依赖插件原始导出已被解析**: 若插件版本不含相应导出, 宿主拿到的是空地址, 不会调用打印入口, 代理也就不会进入重试; 日志中可见 `plugin: resolve ... MISSING`. `reason=no_start_fn` 仅是防御性分支, 正常路径不会出现.
* 认证/授权帧 (`0x040D` / `0x040E`) 在打印机与多色系统之间传输, 不经过切片软件, 本工具不涉及该链路, 也不试图绕过.

## 5. 判定表: 现象 -> 结论

日志路径 `%APPDATA%\BambuStudio\bs_patch_<pid>.log` (字段说明见 [log-reference.md](log-reference.md)).

| 现象 | 日志特征 | 结论 | 下一步 |
| --- | --- | --- | --- |
| 无弹窗, 打印机面板显示 "打印取消", 切片软件任务显示 `N/A` | `plugin: ... ret=0`, `inbound-*` 中 `gcode_state` 从 `PREPARE` 回到 `IDLE` 且无 `print_error`; 随后有 `retry: silent cancel` / `retry: dispatch` / `retry: redispatched` | 打印机在准备阶段静默丢弃作业, 自动重试已介入 | 查看 `retry:` 各行; `retry: give up reason=...` 表示本次未能恢复 |
| 同上, 重试后最终打印 | `retry: redispatched ...` 后出现 `retry: prepare` 与 `retry: running` | 重试成功, 新任务被打印机接管 | 无需处理 |
| 无弹窗, 打印机面板无任何反应 | `ret=0`, 此后从未出现 `"gcode_state":"PREPARE"`, 也没有 `retry:` 行 | 命令未到达打印机 (或云端传输尚未完成); 自动重试按设计不介入 | 检查打印机侧与网络 |
| 弹出 "Failed to send the print job. Please try again." | `plugin: bambu_network_start_local_print ret=-4030` (或其它负值) | MQTT publish 失败 | 检查局域网连通性 / 访问码 / 打印机是否位于同一网段 |
| 弹出 "Failed to upload file to ftp. Please try again." | `ret=-4020` | FTP 上传失败 | 检查打印机存储, SD 卡状态, 网络带宽 |
| 出现 `fast_retry: fallback ...` 且随后 `retry: dispatch ...` | `reason=no_ack` / `no_prepare` / `rejected` / `send_failed` / `bad_payload` | 快速回放未被打印机接管, 已自动回退插件重新上传下发 | 若频繁回退, 检查打印机固件行为; 可设 `fast_retry=0` 直接走插件 |
| 反复 `retry: give up reason=limit` | 连续 `retry_max` 次均被丢弃 | 打印机侧持续拒绝 | 检查打印机侧状态与多色系统; 可临时调大 `retry_max` 观察 |
| 反复 `retry: give up reason=no_prepare_after_dispatch` | 重新下发后等待超时仍无 `PREPARE` | 插件调用返回 0, 但打印机未接管新任务 | 检查打印机侧; 尝试调大 `retry_prepare_timeout_ms` 排除慢速下载 |
| 反复 `retry: give up reason=start_failed` | `dispatch ... rc=<非零>` | 重试调用插件入口失败 | 依据 `rc` 与 `retry: start update` 行定位 |
| 无任何 `retry:` 行且 `config` 中 `auto_retry=1` | 检查 `plugin: resolve ... wrapper=` 是否存在 | start_* 导出未被宿主解析或捕获失败 | 确认日志中 `plugin: resolve bambu_network_start_print` 等行 |
