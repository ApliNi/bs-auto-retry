#pragma once
#include <windows.h>

// 代理 DLL (msimg32.dll) 将参考 DLL 的五个导出转发到 msimg32_orig.dll,
// 后者是位于同目录下且与 System32\msimg32.dll 字节完全一致的副本.
// BambuStudio.dll 静态导入了其中两个 (AlphaBlend, GradientFill), gdi32 可能
// 按名称请求 vSetDdrawflag/DllInitialize, 因此这五个名称都必须存在于本模块中.
namespace Exports {

// 槽位顺序是与 thunks.asm 之间的 ABI 约定的一部分; 请勿重排.
enum Slot : size_t {
    kAlphaBlend = 0,
    kDllInitialize = 1,
    kGradientFill = 2,
    kTransparentBlt = 3,
    kVSetDdrawflag = 4,
    kCount = 5,
};

// 先用 bs_export_stub() 填充槽位, 然后尝试绑定真实函数. 由
// DllMain(PROCESS_ATTACH) 调用: 失败时每个导出仍返回 0, 这只会让 host 的调用
// 失败, 而不会导致 host 加载失败. 幂等; 失败后再次调用不会执行任何操作.
bool Load();

}  // namespace Exports

// 解析后的目标地址, 每个导出一个, 顺序与 Exports::Slot 一致. 由
// Exports::Load() 填充, 并由 thunks.asm 中的 jmp thunk 读取.
extern "C" void* g_exports[Exports::kCount];

// 返回 0 (nullptr/FALSE), 只有在 msimg32_orig.dll 无法加载或缺少某个导出时
// 才会被调用.
extern "C" void* bs_export_stub();
