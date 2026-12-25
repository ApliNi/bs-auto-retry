; MASM x64 导出转发器.
;
; 五个 msimg32.dll 导出, 每个都是通过 g_exports 的单条尾跳转.

option casemap:none

EXTERN g_exports:QWORD

.code

; msimg32.dll 导出转发器 ------------------------------------------------
;
; 每个导出通过其在 g_exports 中的槽位执行一条尾跳转, 顺序为:
; AlphaBlend, DllInitialize, GradientFill, TransparentBlt, vSetDdrawflag
; (exports.h 中的 Exports::Slot, 由 exports.cpp 解析). 该跳转不触碰任何
; 寄存器 (地址来自 RIP 相对槽位), 不触碰任何栈槽, 也不触碰调用者拥有的标志,
; 因此 ABI 与目标函数一致: 这五个名称可以用任意签名调用.
;
; 这些是叶帧: 返回地址保持在调用者 call 指令放置的位置, 且序言为空, 因此
; 不需要 RUNTIME_FUNCTION 条目.

Fwd MACRO symname:REQ, slot:REQ
symname PROC
    jmp     qword ptr [g_exports + slot]
symname ENDP
ENDM

Fwd AlphaBlend, 0
Fwd DllInitialize, 8
Fwd GradientFill, 16
Fwd TransparentBlt, 24
Fwd vSetDdrawflag, 32

END
