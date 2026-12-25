#pragma once
#include <string>

namespace Notify {

// 在屏幕右下角显示一条非激活的置顶提示. text 为 UTF-8; duration_ms <= 0 时
// 使用 4000. 由任意线程调用, 不阻塞调用方, 不抢焦点.
void Show(const std::string& utf8_text, int duration_ms);

// 测试钩子: 设置后 Show 只调用该回调, 不创建窗口或线程; 传 nullptr 恢复.
void SetTestSink(void (*sink)(const std::string& utf8_text, int duration_ms));

}  // namespace Notify
