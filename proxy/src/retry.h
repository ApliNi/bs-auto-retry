#pragma once
#include <cstdint>
#include <string>

#include "print_params.h"

namespace Retry {

// 插件 start_print 与 start_local_print_with_record 使用同一个五参数签名.
typedef int (*StartPrintFn)(void*, bbl::PrintParams, bbl::OnUpdateStatusFn, bbl::WasCancelledFn, bbl::OnWaitFn);
// 插件 start_local_print 不带 wait 回调.
typedef int (*StartLocalPrintFn)(void*, bbl::PrintParams, bbl::OnUpdateStatusFn, bbl::WasCancelledFn);

// channel 为 "cloud" 或 "local"; json 是 host 发送的原始命令.
void OnOutbound(void* agent, const char* channel, const std::string& dev, const std::string& json, int qos,
                int flag);
// channel 为 "cloud" 或 "local"; json 是打印机推送的原始消息.
void OnInbound(void* agent, const char* channel, const std::string& dev, const std::string& json);
// name 为编排导出的原始名称; params 是 host 传入的打印参数.
void OnStartRequest(void* agent, const char* name, const bbl::PrintParams& params);
// host 的打印入口返回后调用; rc < 0 时丢弃捕获的请求, 避免用户已看到失败提示
// 之后仍被自动重新下发.
void OnStartResult(void* agent, const char* name, int rc);
// 插件销毁 agent 前调用: 作废与该 agent 绑定的挂起重试.
void OnAgentDestroyed(void* agent);
// 由 worker 线程周期调用 (约 200ms 一次).
void Tick();

// 注册插件的原始导出地址, 供重试时绕过包装函数直接调用:
// "bambu_network_start_print" / "bambu_network_start_local_print" /
// "bambu_network_start_local_print_with_record". host 解析这些导出时由
// hooks.cpp 调用.
void SetStartFunction(const char* name, void* fn);

// 注册插件的原始发送导出地址, 供快速回放复用已回显的 project_file:
// "bambu_network_send_message" (cloud) 与
// "bambu_network_send_message_to_printer" (local). host 解析这些导出时由
// hooks.cpp 调用.
void SetSendFunction(const char* name, void* fn);

// 测试钩子: 假的毫秒时钟.
void SetClockForTest(uint64_t (*fn)());

}  // namespace Retry
