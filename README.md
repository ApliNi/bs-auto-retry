# bs-auto-retry

面向 Bambu Studio 官方切片软件的 `msimg32.dll` 代理补丁. 当打印任务在打印机侧被静默取消时, 再次调用插件原始的打印入口重新下发任务, 并记录下发与状态报文供诊断. 本工具不修改官方文件, 不替换可执行文件, 不重新编译切片软件; 全部改写仅在进程内存中完成, 官方更新可照常覆盖其自身文件.

- 目标版本: Bambu Studio `02.09.02.62` (Windows x64).
- 实现原理: `BambuStudio.dll` 静态导入 `msimg32.dll` (导出 `AlphaBlend` / `GradientFill`), 官方目录默认不含该文件. 放置同名代理后, 由代理将全部 5 个导出转发至系统原件 `msimg32_orig.dll`, 同时挂钩宿主的 `GetProcAddress` 解析, 捕获 `start_print` / `start_local_print` / `start_local_print_with_record` 的调用参数与插件原始地址; 判定静默取消后, 由后台线程直接调用同一插件的原始入口重新下发.

## 快速开始

```bat
:: 构建并执行全部自测 (需要 Visual Studio 的 cl / link / ml64 与 Python 3)
python build.py --test

:: 安装到默认目录 (需要管理员权限, 脚本会申请提权)
python install.py

:: 卸载 (保留配置文件与日志)
python uninstall.py
```

安装完成后正常启动 Bambu Studio. 补丁日志默认位于 `%APPDATA%\BambuStudio\bs_patch_<pid>.log`, 可由 `log_dir` 改到其他目录. 官方更新仅覆盖其自身文件清单, `msimg32.dll` / `msimg32_orig.dll` / `bs_auto_retry.ini` 通常保持原样.

## 目录结构

```
build.py            构建, 自测与 dist/ 打包
install.py          安装 (提权, md5 校验, 清理旧版 version.dll 布局)
uninstall.py        卸载
bs_auto_retry.ini   配置文件 (安装时复制到应用目录)
proxy/              代理源码与测试
  src/              dllmain/hooks/retry/log/common/pe_image/exports/thunks/print_params
  test/             6 个自测程序 (假时钟 / 假插件入口 / 真实插件加载)
docs/               根因分析, 日志判读
dist/               构建产物 (安装所需的三个文件)
```

| 文档 | 内容 |
| --- | --- |
| [docs/analysis.md](docs/analysis.md) | 失效环节分析, 重试机制与边界 |
| [docs/log-reference.md](docs/log-reference.md) | 日志字段说明, 判读方法与最小反馈信息 |

## 功能

| 能力 | 说明 |
| --- | --- |
| 导出转发 | 将 `System32\msimg32.dll` 的全部 5 个导出转发至经 md5 校验的原件副本, 其他模块调用不受影响 |
| 诊断记录 | 记录 `bambu_network_*` 出入站报文与返回码, 用于定位打印任务失败的环节 |
| 失败自动重试 | 当打印任务在准备阶段静默取消 (`PREPARE` 阶段无错误码退回 `IDLE`) 时, 优先快速回放已上传的任务命令 (生成新任务标识, 跳过重新上传 3MF); 回放未被接管时自动回退为调用插件原始打印入口重新下发 |
| 状态提示 | 检测到丢弃、重新下发、重试成功或放弃时, 在屏幕右下角显示短暂的非激活置顶浮层 |

失败自动重试默认启用.

## 配置 (`bs_auto_retry.ini`)

| 键 | 默认值 | 含义 |
| --- | --- | --- |
| `auto_retry` | 1 | 静默取消后自动重试 |
| `retry_max` | 7 | 最大重试次数, 有效范围 0..10 |
| `retry_delay_ms` | 1000 | 判定静默取消后到重试前的等待时间 (毫秒), 有效范围 0..60000 |
| `retry_window_ms` | 300000 | `PREPARE` 之后退回 `IDLE` 的最大间隔 (毫秒), 超过则不计为静默取消, 有效范围 1000..600000 |
| `retry_prepare_timeout_ms` | 60000 | 重新下发后等待新 `PREPARE` 的上限 (毫秒), 下载百分比 `gcode_file_prepare_percent` 增长时重新计时, 有效范围 10000..600000 |
| `fast_retry` | 1 | 优先快速回放已上传的任务命令; 0 表示始终重新调用插件打印入口 |
| `fast_retry_ack_ms` | 3000 | 快速回放后等待打印机接管 (`PREPARE` / `RUNNING`) 的上限 (毫秒); 收到成功回显时重新计时, 有效范围 500..10000 |
| `notify` | 1 | 显示重试状态浮层 |
| `notify_duration_ms` | 4000 | 单条浮层的停留时间 (毫秒), 有效范围 1000..15000 |
| `log_inbound` / `log_outbound` | 1 | 是否记录出入站报文 |
| `wrap_inbound` | 1 | 是否记录入站报文与入站断流告警; 自动重试开启时回调仍会被包装以满足其观察需求 |
| `log_dir` | `%APPDATA%\BambuStudio` | 日志目录, 支持环境变量 |
| `host_exe` | `bambu-studio.exe` | 允许补丁生效的宿主进程名, 以逗号分隔 |

从旧版本升级时安装脚本会保留现有 `bs_auto_retry.ini`, 新的默认等待时间只对新配置生效. 旧配置可手动把 `retry_delay_ms` 改为 `1000`、`retry_prepare_timeout_ms` 改为 `60000`; 新增的 `fast_retry` / `fast_retry_ack_ms` / `notify` / `notify_duration_ms` 未写入时自动取新默认值. 如需完全采用新默认配置, 删除旧文件后重新运行 `install.py`.

## 自动重试判据与边界

静默取消的判定需同时满足: 目标设备曾报告 `PREPARE`, 之后回退至 `IDLE` (仅接受 `IDLE`), 期间未出现 `RUNNING` 或打印进度 (`progress > 0`, 文件下载进度 `gcode_file_prepare_percent` 不计入), 距 `PREPARE` 不超过 `retry_window_ms`, 不存在非零 `print_error`, 且宿主未发送 `{"command":"stop"}`. 满足条件后, 等待 `retry_delay_ms`, 优先快速回放, 最多 `retry_max` 次.

- **用户取消不触发重试**: 切片软件侧取消由宿主发送 `{"command":"stop"}`; 打印机面板侧取消通常以 `FAILED` 与 `print_error` 结束. 两类信号均会阻止重试, 仅 `PREPARE` 阶段无错误的 `IDLE` 可能触发重试; 若某固件把面板取消也表现为无错误 `IDLE`, 则两者无法区分.
- **下载耗时不计入判定窗口**: 文件下载发生在 `PREPARE` 阶段, 首次判定以 `PREPARE` 为起点. 重试后只要下载百分比 `gcode_file_prepare_percent` 持续增长就刷新等待时间, 下载进行中不会被判定为任务被丢弃; 整包状态里常驻的固定百分比不会延长等待.
- **快速回放**: 打印机的 `project_file` 成功回显里带着已上传文件的签名 URL 与完整命令字段. 回放时复用这份载荷, 把任务标识字段改写成新任务 (`job_id` / `task_id` / `subtask_id` / `project_id` / `timestamp` / `sequence_id`, 新 id 由当前任务 id 递增而不跨进程复用), 保留 `url` / `md5` 等, 再按宿主入口经插件原有 `send_message_to_printer` (局域网) 或 `send_message` (云端) 原始导出直接发送, 跳过插件重新上传 3MF. 只有打印机真正进入 `PREPARE` 或 `RUNNING` 才算回放被接管; 发送失败、回显被拒 (`result != success`) 或 `fast_retry_ack_ms` 内未进入 `PREPARE` / `RUNNING` 时, 自动回退到调用插件原始打印入口, 不额外消耗重试次数. 若没有可用回显 (无 `url`) 或缺少发送导出, 直接走插件入口.
- **插件回退**: 重新调用插件的原始打印入口, 插件会再次登记任务并按自身流程下发, 可能重新上传 3MF. 若重新下发后打印机仍未进入 `PREPARE`, 日志记为 `reason=no_prepare_after_dispatch`; 若插件调用返回非零, 记为 `reason=start_failed`.
- **状态提示**: `notify=1` 时, 右下角浮层分别提示 "检测到丢弃正在自动重试 (n/max)"、"已重新下发, 打印机准备中 (n/max)"、"自动重试成功, 已开始打印"、"自动重试未成功, 请手动重新发送". 不打扰的场景: 初始任务 `print_error`、宿主取消 (`stop`)、超出判定窗口、设备不匹配、新打印取代、agent 销毁、没有可重发的宿主请求; 浮层不抢焦点, 点击即隐藏, 可使用 `notify=0` 关闭.
- **同一时刻只观察一个任务**: 以最后收到的 `project_file` 回显为观察对象; 多台打印机并发下发时, 仅最后一个任务会被重试. 重试调用进行期间若开始新的打印, 旧循环会被作废, 但两次插件调用仍可能短暂并发, 应尽量避免.
- **仅提供概率缓解**: 任务丢弃发生在打印机的 "Preparing AMS" 阶段, 切片软件侧无法改变该结果, 只能提高最终打印成功的概率.

## 失效形态

"下发随机失败"的表现是打印机丢弃已接收的任务, 而非切片软件发送失败:

```
切片软件 --project_file--> 打印机     打印机返回 {"result":"success"}
                           gcode_file_prepare_percent 从 0 增至 100 (文件接收完成)
                           打印机进入 PREPARE, 在 "Preparing AMS" (stg_cur=77) 停留 7~11 秒
                           退回 IDLE    面板显示"打印取消", 切片软件界面显示 N/A
```

失败时打印机不返回 `print_error`, `fail_reason` 或新 HMS; 与成功样本相比, `project_file` 载荷仅任务标识字段不同, AMS 槽位状态一致. 切片软件将返回码 `>=0` 视为发送成功, 仅记录 `print_job: send ok.` 后转入状态监控, 不校验打印机是否真正开始打印. 丢弃环节位于打印机的 "Preparing AMS" 阶段, 随机性来自固件或多色系统一侧. 详见 [docs/analysis.md](docs/analysis.md).

## 限制

- **安全软件可能拦截**: Program Files 中的未签名 DLL 可能被安全软件隔离. 隔离后宿主加载系统 `msimg32.dll`, Bambu Studio 仍可启动, 但补丁不会生效; 可通过日志中的 `proxy loaded` 判断.
- **入站回调包装依赖 MSVC `std::function` ABI**: 拷贝操作带有 `__try/__except` 保护, 发生异常时会永久关闭入站记录. 如出现问题, 可设置 `wrap_inbound=0` 停止记录入站报文; 但 `auto_retry=1` 仍需要包装回调, 若连包装也不希望安装, 需同时设置 `auto_retry=0`.
- **快速回放依赖已上传文件与固件行为**: 回放复用回显里的签名 URL (有效期约 1 小时) 并改写任务标识, 保留 `model_id` / `profile_id` 等文件相关字段; 插件重新下发则会生成新的 `model_id` / `profile_id`, 若固件据此判重, 回放会表现为回显失败或等待超时并自动回退到插件入口, 最坏只是多一次回放等待. 回放不经过插件 `start_*` 登记, 宿主侧任务记录可能与打印机状态短暂不同步; 打印机进入 `RUNNING` 后重试状态机即收尾. 可设 `fast_retry=0` 完全关闭回放.
- **不涉及设备认证**: 打印机与多色系统之间的 30 帧认证 / 授权 (`0x040D` / `0x040E`) 不经过切片软件, 本工具不修改该流程.

本项目为自用工具, 按现状提供. 补丁对象 BambuStudio 遵循 AGPLv3; 本仓库不包含其代码或二进制文件.
