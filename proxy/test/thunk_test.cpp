// 验证五个 msimg32.dll 导出转发器通过 g_exports 的正确槽位跳转, 且在槽位
// 未绑定时回退到 bs_export_stub (返回 0).

#include <windows.h>

#include <cstdint>
#include <cstdio>

#include "exports.h"

// SDK 头文件未声明; 在 test_host 中通过我们的导入库 (代理 DLL 的导出) 解析,
// 这里直接从 thunks.obj 解析.
extern "C" void WINAPI vSetDdrawflag(void);
extern "C" ULONG WINAPI DllInitialize(ULONG_PTR);

namespace {

// g_exports 的槽位顺序, 参见 exports.h 中的 Exports::Slot.
using Exports::kAlphaBlend;
using Exports::kDllInitialize;
using Exports::kGradientFill;
using Exports::kCount;
using Exports::kTransparentBlt;
using Exports::kVSetDdrawflag;

int g_failures = 0;

void Check(bool ok, const char* what) {
    printf("[%s] %s\n", ok ? " OK " : "FAIL", what);
    if (!ok) ++g_failures;
}

void* g_seen[8] = {};

// --- msimg32 导出的假实现 ------------------------------------------

BOOL WINAPI FakeAlphaBlend(HDC dst, int xd, int yd, int wd, int hd, HDC src, int xs, int ys, int ws, int hs,
                           BLENDFUNCTION blend) {
    g_seen[0] = dst;
    g_seen[1] = reinterpret_cast<void*>(static_cast<intptr_t>(xd));
    g_seen[2] = src;
    g_seen[3] = reinterpret_cast<void*>(static_cast<intptr_t>(ws));
    g_seen[4] = reinterpret_cast<void*>(static_cast<intptr_t>(blend.SourceConstantAlpha));
    (void)xd; (void)yd; (void)wd; (void)hd; (void)xs; (void)ys; (void)hs;
    return TRUE;
}

ULONG WINAPI FakeDllInitialize(ULONG_PTR reason) {
    g_seen[0] = reinterpret_cast<void*>(reason);
    return 0x1234;
}

BOOL WINAPI FakeGradientFill(HDC hdc, PTRIVERTEX vertex, ULONG vertex_count, PVOID mesh, ULONG mesh_count,
                             ULONG mode) {
    g_seen[0] = hdc;
    g_seen[1] = vertex;
    g_seen[2] = reinterpret_cast<void*>(static_cast<uintptr_t>(vertex_count));
    g_seen[3] = mesh;
    g_seen[4] = reinterpret_cast<void*>(static_cast<uintptr_t>(mesh_count));
    g_seen[5] = reinterpret_cast<void*>(static_cast<uintptr_t>(mode));
    return TRUE;
}

BOOL WINAPI FakeTransparentBlt(HDC dst, int xd, int yd, int wd, int hd, HDC src, int xs, int ys, int ws, int hs,
                               UINT key) {
    g_seen[0] = dst;
    g_seen[1] = src;
    g_seen[2] = reinterpret_cast<void*>(static_cast<intptr_t>(wd));
    g_seen[3] = reinterpret_cast<void*>(static_cast<intptr_t>(hs));
    g_seen[4] = reinterpret_cast<void*>(static_cast<uintptr_t>(key));
    (void)xd; (void)yd; (void)hd; (void)xs; (void)ys; (void)ws;
    return TRUE;
}

int g_ddrawflag_calls = 0;

void WINAPI FakeSetDdrawFlag() {
    ++g_ddrawflag_calls;
}

// 每个槽位都从桩开始, 就像从未找到 msimg32_orig.dll 的代理一样;
// 此时转发调用必须返回 0, 而不是崩溃.
void StubAllSlots() {
    for (int i = 0; i < kCount; ++i) g_exports[i] = reinterpret_cast<void*>(&bs_export_stub);
}

}  // namespace

int main() {
    // --- msimg32 导出转发器 -----------------------------------------
    printf("     g_exports = %p (5 个槽位)\n", static_cast<void*>(g_exports));

    StubAllSlots();
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    Check(AlphaBlend(nullptr, 0, 0, 0, 0, nullptr, 0, 0, 0, 0, blend) == FALSE,
          "AlphaBlend 桩槽位返回 0");
    Check(DllInitialize(0) == 0, "DllInitialize 桩槽位返回 0");
    Check(GradientFill(nullptr, nullptr, 0, nullptr, 0, 0) == FALSE, "GradientFill 桩槽位返回 0");
    Check(TransparentBlt(nullptr, 0, 0, 0, 0, nullptr, 0, 0, 0, 0, 0) == FALSE,
          "TransparentBlt 桩槽位返回 0");
    {
        g_ddrawflag_calls = 0;
        vSetDdrawflag();
        Check(g_ddrawflag_calls == 0, "vSetDdrawflag 桩槽位为空操作");
    }

    g_exports[kAlphaBlend] = reinterpret_cast<void*>(&FakeAlphaBlend);
    g_exports[kDllInitialize] = reinterpret_cast<void*>(&FakeDllInitialize);
    g_exports[kGradientFill] = reinterpret_cast<void*>(&FakeGradientFill);
    g_exports[kTransparentBlt] = reinterpret_cast<void*>(&FakeTransparentBlt);
    g_exports[kVSetDdrawflag] = reinterpret_cast<void*>(&FakeSetDdrawFlag);

    for (void*& slot : g_seen) slot = nullptr;
    blend.SourceConstantAlpha = 0x5A;
    Check(AlphaBlend(nullptr, 7, 0, 0, 0, nullptr, 0, 0, 9, 0, blend) == TRUE, "AlphaBlend 转发返回值");
    Check(g_seen[0] == nullptr && g_seen[1] == reinterpret_cast<void*>(static_cast<intptr_t>(7)) &&
              g_seen[3] == reinterpret_cast<void*>(static_cast<intptr_t>(9)) &&
              g_seen[4] == reinterpret_cast<void*>(static_cast<intptr_t>(0x5A)),
          "AlphaBlend 跳板转发其参数");

    for (void*& slot : g_seen) slot = nullptr;
    Check(DllInitialize(0x42) == 0x1234, "DllInitialize 转发返回值");
    Check(g_seen[0] == reinterpret_cast<void*>(static_cast<uintptr_t>(0x42)), "DllInitialize 跳板转发其参数");

    for (void*& slot : g_seen) slot = nullptr;
    TRIVERTEX vertex{};
    int mesh = 0;
    Check(GradientFill(nullptr, &vertex, 2, &mesh, 1, 3) == TRUE, "GradientFill 转发返回值");
    Check(g_seen[1] == &vertex && g_seen[2] == reinterpret_cast<void*>(static_cast<uintptr_t>(2)) &&
              g_seen[3] == &mesh && g_seen[5] == reinterpret_cast<void*>(static_cast<uintptr_t>(3)),
          "GradientFill 跳板转发其参数");

    for (void*& slot : g_seen) slot = nullptr;
    Check(TransparentBlt(nullptr, 1, 2, 3, 0, nullptr, 0, 0, 0, 4, 0xFF) == TRUE,
          "TransparentBlt 转发返回值");
    Check(g_seen[2] == reinterpret_cast<void*>(static_cast<intptr_t>(3)) &&
              g_seen[3] == reinterpret_cast<void*>(static_cast<intptr_t>(4)) &&
              g_seen[4] == reinterpret_cast<void*>(static_cast<uintptr_t>(0xFF)),
          "TransparentBlt 跳板转发其参数");

    g_ddrawflag_calls = 0;
    vSetDdrawflag();
    Check(g_ddrawflag_calls == 1, "vSetDdrawflag 跳板到达已绑定的函数");

    printf("\n%s (%d 个失败)\n", g_failures ? "RESULT: FAILED" : "RESULT: PASSED", g_failures);
    return g_failures ? 1 : 0;
}
