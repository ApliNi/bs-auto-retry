#include "notify.h"

#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>
#include <utility>

#include "common.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

// 右下角置顶提示: 专用 UI 线程 + 可复用的隐藏弹出窗口.
// Show 可在任意线程任意频率调用, 只写入 pending 文本并唤醒 UI 线程, 绝不等待
// 线程或窗口创建; 窗口尚未就绪时, UI 线程创建后立即取走 pending 显示.

namespace {

constexpr UINT kMsgNotify = WM_APP + 1;
constexpr UINT_PTR kHideTimer = 1;
constexpr int kDefaultDurationMs = 4000;
constexpr wchar_t kClassName[] = L"BsAutoRetryNotify";

struct SharedState {
    std::mutex mu;
    std::atomic<void (*)(const std::string&, int)> sink{nullptr};
    std::wstring pending_text;
    int pending_duration = 0;
    bool has_pending = false;
    bool thread_started = false;
    std::atomic<HWND> hwnd{nullptr};
};

SharedState& State() {
    static SharedState s;
    return s;
}

// 仅 UI 线程访问.
struct UiState {
    std::wstring text;
    HFONT font = nullptr;
    int font_key = 0;
};

UiState& Ui() {
    static UiState u;
    return u;
}

std::wstring ToUtf16(const std::string& s) {
    if (s.empty()) return {};
    const int len = static_cast<int>(s.size());
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), len, nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), len, w.data(), n);
    return w;
}

double GetScale() {
    int dpi = 96;
    HDC dc = GetDC(nullptr);
    if (dc) {
        const int v = GetDeviceCaps(dc, LOGPIXELSX);
        if (v > 0) dpi = v;
        ReleaseDC(nullptr, dc);
    }
    return static_cast<double>(dpi) / 96.0;
}

HFONT EnsureFont() {
    const double scale = GetScale();
    const int key = static_cast<int>(scale * 100.0 + 0.5);
    if (Ui().font && Ui().font_key == key) return Ui().font;
    if (Ui().font) {
        DeleteObject(Ui().font);
        Ui().font = nullptr;
    }
    const int height = static_cast<int>(16.0 * scale + 0.5);
    Ui().font = CreateFontW(-height, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                            DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
    Ui().font_key = key;
    return Ui().font;
}

struct EnumCtx {
    DWORD pid;
    HWND self;
    HWND best;
    long long best_area;
};

BOOL CALLBACK EnumMainProc(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<EnumCtx*>(lp);
    if (hwnd == ctx->self || !IsWindowVisible(hwnd)) return TRUE;
    if (GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;
    const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) != 0) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid) return TRUE;
    RECT r{};
    if (!GetWindowRect(hwnd, &r)) return TRUE;
    const long long area = static_cast<long long>(r.right - r.left) *
                           static_cast<long long>(r.bottom - r.top);
    if (area > ctx->best_area) {
        ctx->best_area = area;
        ctx->best = hwnd;
    }
    return TRUE;
}

// 取同进程最大可见顶层主窗口所在显示器的工作区; 找不到返回 false.
bool MainWindowWorkArea(RECT* out) {
    EnumCtx ctx{GetCurrentProcessId(), State().hwnd.load(std::memory_order_acquire), nullptr, 0};
    EnumWindows(EnumMainProc, reinterpret_cast<LPARAM>(&ctx));
    if (!ctx.best) return false;
    HMONITOR mon = MonitorFromWindow(ctx.best, MONITOR_DEFAULTTONEAREST);
    if (!mon) return false;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;
    *out = mi.rcWork;
    return true;
}

void Paint(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC dc = BeginPaint(hwnd, &ps);
    if (!dc) return;

    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) {
        EndPaint(hwnd, &ps);
        return;
    }

    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = mem ? CreateCompatibleBitmap(dc, w, h) : nullptr;
    if (mem && bmp) {
        HGDIOBJ old_bmp = SelectObject(mem, bmp);

        HBRUSH bg = CreateSolidBrush(RGB(45, 45, 45));
        FillRect(mem, &rc, bg);
        DeleteObject(bg);

        HPEN pen = CreatePen(PS_SOLID, 1, RGB(110, 110, 110));
        HGDIOBJ old_pen = SelectObject(mem, pen);
        HGDIOBJ old_brush = SelectObject(mem, GetStockObject(NULL_BRUSH));
        Rectangle(mem, 0, 0, w, h);
        SelectObject(mem, old_brush);
        SelectObject(mem, old_pen);
        DeleteObject(pen);

        HFONT font = EnsureFont();
        HGDIOBJ old_font = font ? SelectObject(mem, font) : nullptr;
        SetBkMode(mem, TRANSPARENT);
        SetTextColor(mem, RGB(245, 245, 245));
        RECT tr = rc;
        const int pad = static_cast<int>(16.0 * GetScale() + 0.5);
        tr.left += pad;
        tr.right -= pad;
        if (tr.right < tr.left + 1) tr.right = tr.left + 1;
        DrawTextW(mem, Ui().text.c_str(), static_cast<int>(Ui().text.size()), &tr,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        if (old_font) SelectObject(mem, old_font);

        BitBlt(dc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old_bmp);
    }
    if (bmp) DeleteObject(bmp);
    if (mem) DeleteDC(mem);
    EndPaint(hwnd, &ps);
}

void ApplyNotification(HWND hwnd, const std::wstring& text, int duration_ms) {
    Ui().text = text;

    const double scale = GetScale();
    const int w = static_cast<int>(440.0 * scale + 0.5);
    const int h = static_cast<int>(56.0 * scale + 0.5);
    const int margin = static_cast<int>(16.0 * scale + 0.5);

    RECT work{};
    if (!MainWindowWorkArea(&work)) {
        if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
            work.left = 0;
            work.top = 0;
            work.right = GetSystemMetrics(SM_CXSCREEN);
            work.bottom = GetSystemMetrics(SM_CYSCREEN);
        }
    }
    int x = work.right - w - margin;
    int y = work.bottom - h - margin;
    if (x < work.left) x = work.left;
    if (y < work.top) y = work.top;

    SetWindowPos(hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    InvalidateRect(hwnd, nullptr, FALSE);

    const int dur = duration_ms <= 0 ? kDefaultDurationMs : duration_ms;
    SetTimer(hwnd, kHideTimer, static_cast<UINT>(dur), nullptr);
}

void DrainPending(HWND hwnd) {
    for (;;) {
        std::wstring text;
        int dur = 0;
        {
            auto& st = State();
            std::lock_guard<std::mutex> lock(st.mu);
            if (!st.has_pending) return;
            text.swap(st.pending_text);
            dur = st.pending_duration;
            st.has_pending = false;
        }
        ApplyNotification(hwnd, text, dur);
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    try {
        switch (msg) {
            case kMsgNotify:
                DrainPending(hwnd);
                return 0;
            case WM_PAINT:
                Paint(hwnd);
                return 0;
            case WM_ERASEBKGND:
                return 1;
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;
            case WM_TIMER:
                if (wp == kHideTimer) {
                    KillTimer(hwnd, kHideTimer);
                    ShowWindow(hwnd, SW_HIDE);
                }
                return 0;
            case WM_LBUTTONDOWN:
            case WM_RBUTTONDOWN:
                KillTimer(hwnd, kHideTimer);
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            case WM_DESTROY:
                KillTimer(hwnd, kHideTimer);
                if (Ui().font) {
                    DeleteObject(Ui().font);
                    Ui().font = nullptr;
                    Ui().font_key = 0;
                }
                PostQuitMessage(0);
                return 0;
            default:
                break;
        }
    } catch (...) {
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void MarkThreadStopped() {
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mu);
    st.thread_started = false;
}

DWORD WINAPI UiThreadProc(LPVOID) {
    HMODULE inst = bspatch::Instance();
    if (!inst) inst = GetModuleHandleW(nullptr);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClassName;
    const ATOM atom = RegisterClassExW(&wc);
    if (!atom && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        MarkThreadStopped();
        return 0;
    }

    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                kClassName, L"", WS_POPUP, 0, 0, 440, 56, nullptr, nullptr, inst,
                                nullptr);
    if (!hwnd) {
        if (atom) UnregisterClassW(kClassName, inst);
        MarkThreadStopped();
        return 0;
    }

    State().hwnd.store(hwnd, std::memory_order_release);
    PostMessageW(hwnd, kMsgNotify, 0, 0);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    State().hwnd.store(nullptr, std::memory_order_release);
    if (atom) UnregisterClassW(kClassName, inst);
    MarkThreadStopped();
    return 0;
}

}  // namespace

namespace Notify {

void Show(const std::string& utf8_text, int duration_ms) {
    auto& st = State();
    if (auto sink = st.sink.load(std::memory_order_acquire)) {
        sink(utf8_text, duration_ms <= 0 ? kDefaultDurationMs : duration_ms);
        return;
    }

    std::wstring w = ToUtf16(utf8_text);
    bool start = false;
    {
        std::lock_guard<std::mutex> lock(st.mu);
        st.pending_text = std::move(w);
        st.pending_duration = duration_ms;
        st.has_pending = true;
        if (!st.thread_started) {
            st.thread_started = true;
            start = true;
        }
    }

    if (start) {
        HANDLE thread = CreateThread(nullptr, 0, UiThreadProc, nullptr, 0, nullptr);
        if (thread) {
            CloseHandle(thread);
        } else {
            MarkThreadStopped();  // 线程创建失败; 保留 pending, 下次 Show 重试.
        }
        return;
    }

    HWND hwnd = st.hwnd.load(std::memory_order_acquire);
    if (hwnd) PostMessageW(hwnd, kMsgNotify, 0, 0);
    // 否则窗口尚未创建, UI 线程就绪后会用 WM_APP_NOTIFY 取走 pending.
}

void SetTestSink(void (*sink)(const std::string& utf8_text, int duration_ms)) {
    State().sink.store(sink, std::memory_order_release);
}

}  // namespace Notify
