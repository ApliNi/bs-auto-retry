#pragma once
#include <windows.h>

namespace Hooks {
// 在目标模块的 IAT 中挂钩 KERNEL32!GetProcAddress, 以便包装对
// bambu_network_* 的解析. 安装成功时返回 true.
bool Install(HMODULE target);
// 由 worker 线程周期调用 (约 200ms 一次).
void WatchdogTick();

// 解析插件导出的包装函数, 行为与 GetProcAddress 钩子完全一致. 对外暴露
// 以便测试在没有插件 agent 的情况下驱动包装函数.
FARPROC WrapName(const char* name, FARPROC fn, HMODULE module = nullptr);
}
