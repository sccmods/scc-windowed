// ConvictionWindowed - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, 32-bit).
// Alt+Enter / F11 toggle between borderless fullscreen and a normal window, without ever asking
// the D3D9 device for exclusive fullscreen. That makes the toggle work under DXVK (and with
// FusionFix's WindowedMode): the device stays windowed, so the game's own Alt+Enter ->
// "ToggleFullscreen" path does nothing useful there.
//
// How it works:
//   * A watcher thread finds this process's game window (class
//     "convictionUnrealWWindowsViewportWindow") and subclasses it (GWLP_WNDPROC). It re-subclasses
//     if the window is recreated or someone replaces the procedure.
//   * The subclass eats WM_SYSKEYDOWN/UP + WM_SYSCHAR for Alt+Enter and WM_KEYDOWN/UP for F11, so
//     the game's ToggleFullscreen exec (0x8EF363) and the F11 "Brightness +" message path never
//     see them, and toggles:
//       fullscreen: WS_POPUP, rect = the monitor the window is on
//       windowed:   WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU|WS_MINIMIZEBOX (+ WS_THICKFRAME|
//                   WS_MAXIMIZEBOX with Resizable=1), client size from the INI or a scale of the
//                   monitor, centred on the first switch, then wherever the user moved it.
//   * The SetWindowPos sends WM_SIZE to the game's window procedure (0x8F1A20). Its windowed path
//     (0x8F1CD3..0x8F1D06) resizes the viewport to the new client size, so the backbuffer and the
//     menu mouse mapping follow the window.
//   * The subclass and the ClipCursor hook are installed even with Enable=0 and then pass every
//     message / call straight through, so ConvictionReload can switch the mod on and off live.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <share.h>
#define SCC_LOG_LOCK  // Log() serialises on g_logLock
#include "scc.h"

using scc::g_log;
using scc::g_logLock;
using scc::g_ini;
using scc::OpenLog;
using scc::Log;
using scc::ReadFloat;

namespace {

char g_dir[MAX_PATH];

// ---------------------------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------------------------
struct Settings {
    bool altEnter = true;
    bool f11 = true;
    int startMode = 0;      // 0 = leave the window as the game/FusionFix made it, 1 = fullscreen, 2 = windowed
    int width = 0;          // windowed client size; 0 = Scale * monitor size
    int height = 0;
    float scale = 0.75f;
    int posX = -100000;     // windowed position (window top-left); -100000 = centred
    int posY = -100000;
    bool resizable = false;
    bool topmostFix = true; // drop WS_EX_TOPMOST when windowed
} g_s;
volatile bool g_enabled = true;  // [Windowed] Enable; off = the subclass and hooks pass everything through

void LoadSettings(bool log) {
    g_enabled = GetPrivateProfileIntA("Windowed", "Enable", 1, g_ini) != 0;
    g_s.altEnter = GetPrivateProfileIntA("Windowed", "AltEnter", 1, g_ini) != 0;
    g_s.f11 = GetPrivateProfileIntA("Windowed", "F11", 1, g_ini) != 0;
    g_s.startMode = GetPrivateProfileIntA("Windowed", "StartMode", 0, g_ini);
    g_s.width = GetPrivateProfileIntA("Windowed", "Width", 0, g_ini);
    g_s.height = GetPrivateProfileIntA("Windowed", "Height", 0, g_ini);
    g_s.scale = ReadFloat("Windowed", "Scale", 0.75f);
    if (g_s.scale < 0.2f) g_s.scale = 0.2f;
    if (g_s.scale > 1.0f) g_s.scale = 1.0f;
    // Blank = centred (GetPrivateProfileInt would turn a blank value into 0).
    g_s.posX = (int)ReadFloat("Windowed", "X", -100000.0f);
    g_s.posY = (int)ReadFloat("Windowed", "Y", -100000.0f);
    g_s.resizable = GetPrivateProfileIntA("Windowed", "Resizable", 0, g_ini) != 0;
    if (log)
        Log("Settings: Enable=%d AltEnter=%d F11=%d StartMode=%d Width=%d Height=%d Scale=%.2f X=%d Y=%d Resizable=%d",
            g_enabled, g_s.altEnter, g_s.f11, g_s.startMode, g_s.width, g_s.height, g_s.scale, g_s.posX, g_s.posY,
            g_s.resizable);
}

// ---------------------------------------------------------------------------------------------
// Window state
// ---------------------------------------------------------------------------------------------
const char kClass[] = "convictionUnrealWWindowsViewportWindow";

HWND g_hwnd = nullptr;
WNDPROC g_orig = nullptr;
bool g_unicode = false;
volatile LONG g_windowed = -1;  // -1 unknown, 0 fullscreen (borderless), 1 windowed
bool g_haveWinRect = false;
RECT g_winRect{};               // windowed window rect (outer) that is kept while windowed
bool g_inToggle = false;
bool g_userMove = false;        // inside the user's title-bar drag / resize loop
bool g_zoomOp = false;          // inside our maximize / restore
bool g_haveZoomRect = false;
RECT g_zoomRect{};              // the maximized rect, kept while maximized

// ClipCursor: the game confines the cursor to the client area even in menus, so the title bar
// can't be reached. While windowed and the cursor is visible (menus), the confinement is dropped.
typedef BOOL(WINAPI* ClipCursor_t)(const RECT*);
ClipCursor_t g_realClip = nullptr;
const DWORD kClipIat = 0xF298D8;  // Conviction_game.exe IAT slot USER32!ClipCursor

bool CursorShowing() {
    CURSORINFO ci{sizeof(ci)};
    return GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING);
}

BOOL WINAPI HookClipCursor(const RECT* r) {
    if (r && g_enabled && g_windowed == 1 && CursorShowing()) r = nullptr;
    return g_realClip(r);
}

void HookClipIat() {
    HMODULE exe = GetModuleHandleA(nullptr);
    if ((DWORD)(UINT_PTR)exe != 0x400000) return;
    // Check that the slot really is the ClipCursor import of this build.
    auto* dos = (IMAGE_DOS_HEADER*)exe;
    auto* nt = (IMAGE_NT_HEADERS*)((BYTE*)exe + dos->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    bool ok = false;
    for (auto* d = (IMAGE_IMPORT_DESCRIPTOR*)((BYTE*)exe + dir.VirtualAddress); d->Name && !ok; ++d) {
        if (_stricmp((char*)exe + d->Name, "USER32.dll") != 0 || !d->OriginalFirstThunk) continue;
        auto* names = (IMAGE_THUNK_DATA*)((BYTE*)exe + d->OriginalFirstThunk);
        auto* slots = (IMAGE_THUNK_DATA*)((BYTE*)exe + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            auto* ibn = (IMAGE_IMPORT_BY_NAME*)((BYTE*)exe + names->u1.AddressOfData);
            if (strcmp((char*)ibn->Name, "ClipCursor") == 0) {
                ok = (DWORD)(UINT_PTR)&slots->u1.Function == kClipIat;
                break;
            }
        }
    }
    if (!ok) {
        Log("ClipCursor IAT slot not found at %08lX, cursor release only by polling", kClipIat);
        return;
    }
    void** slot = (void**)(UINT_PTR)kClipIat;
    DWORD old;
    if (!VirtualProtect(slot, 4, PAGE_READWRITE, &old)) return;
    g_realClip = (ClipCursor_t)*slot;  // may already be FusionFix's wrapper: chain it
    *slot = (void*)HookClipCursor;
    VirtualProtect(slot, 4, old, &old);
    Log("ClipCursor IAT hooked (previous %p)", g_realClip);
}

LRESULT CALLBACK SubProc(HWND, UINT, WPARAM, LPARAM);

LONG_PTR GetLongPtr(HWND h, int idx) {
    return g_unicode ? GetWindowLongPtrW(h, idx) : GetWindowLongPtrA(h, idx);
}
LONG_PTR SetLongPtr(HWND h, int idx, LONG_PTR v) {
    return g_unicode ? SetWindowLongPtrW(h, idx, v) : SetWindowLongPtrA(h, idx, v);
}

RECT MonitorRect(HWND h, bool work) {
    MONITORINFO mi{sizeof(mi)};
    HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
    if (mon && GetMonitorInfoA(mon, &mi)) return work ? mi.rcWork : mi.rcMonitor;
    RECT r{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    return r;
}

bool LooksFullscreen(HWND h) {
    RECT wr, mr = MonitorRect(h, false);
    GetWindowRect(h, &wr);
    LONG style = (LONG)GetLongPtr(h, GWL_STYLE);
    return !(style & WS_CAPTION) && wr.left <= mr.left && wr.top <= mr.top && wr.right >= mr.right &&
           wr.bottom >= mr.bottom;
}

DWORD WindowedStyle() {
    DWORD s = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
    if (g_s.resizable) s |= WS_THICKFRAME;
    return s;
}

void GoWindowed(HWND h) {
    LONG style = (LONG)GetLongPtr(h, GWL_STYLE);
    LONG ex = (LONG)GetLongPtr(h, GWL_EXSTYLE);
    DWORD ns = (style & ~(WS_POPUP | WS_MAXIMIZE | WS_THICKFRAME | WS_MAXIMIZEBOX)) | WindowedStyle();
    DWORD nex = ex & ~(WS_EX_TOPMOST);
    RECT r;
    if (g_haveWinRect) {
        r = g_winRect;
    } else {
        RECT mr = MonitorRect(h, false), wa = MonitorRect(h, true);
        int cw = g_s.width, ch = g_s.height;
        if (cw <= 0 || ch <= 0) {
            cw = (int)((mr.right - mr.left) * g_s.scale + 0.5f);
            ch = (int)((mr.bottom - mr.top) * g_s.scale + 0.5f);
        }
        r = {0, 0, cw, ch};
        AdjustWindowRectEx(&r, ns, FALSE, nex);
        int ow = r.right - r.left, oh = r.bottom - r.top;
        int x, y;
        if (g_s.posX != -100000 && g_s.posY != -100000) {
            x = g_s.posX;
            y = g_s.posY;
        } else {
            x = wa.left + ((wa.right - wa.left) - ow) / 2;
            y = wa.top + ((wa.bottom - wa.top) - oh) / 2;
            if (y < wa.top) y = wa.top;  // keep the title bar reachable
            if (x < wa.left) x = wa.left;
        }
        r = {x, y, x + ow, y + oh};
    }
    // Mark windowed with the target rect first, so the WM_STYLECHANGING / WM_WINDOWPOSCHANGING
    // enforcement below agrees with these calls and with the resize the game does on WM_SIZE.
    g_winRect = r;
    g_haveWinRect = true;
    InterlockedExchange(&g_windowed, 1);
    SetLongPtr(h, GWL_STYLE, (LONG_PTR)ns);
    SetLongPtr(h, GWL_EXSTYLE, (LONG_PTR)nex);
    SetWindowPos(h, HWND_NOTOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top,
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
    RECT cr, wr;
    GetClientRect(h, &cr);
    GetWindowRect(h, &wr);
    Log("-> windowed: window %ld,%ld %ldx%ld, client %ldx%ld, style %08lX", wr.left, wr.top,
        wr.right - wr.left, wr.bottom - wr.top, cr.right, cr.bottom, (LONG)GetLongPtr(h, GWL_STYLE));
}

void GoFullscreen(HWND h) {
    if (IsZoomed(h)) {  // leave maximized first, so the restore rect stays the windowed one
        g_zoomOp = true;
        ShowWindow(h, SW_RESTORE);
        g_zoomOp = false;
    }
    g_haveZoomRect = false;
    InterlockedExchange(&g_windowed, 0);  // g_winRect keeps the last windowed rect
    RECT mr = MonitorRect(h, false);
    LONG style = (LONG)GetLongPtr(h, GWL_STYLE);
    DWORD ns = (style & ~(WS_OVERLAPPEDWINDOW | WS_MAXIMIZE)) | WS_POPUP;
    SetLongPtr(h, GWL_STYLE, (LONG_PTR)ns);
    SetWindowPos(h, HWND_TOP, mr.left, mr.top, mr.right - mr.left, mr.bottom - mr.top,
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
    Log("-> fullscreen (borderless): %ld,%ld %ldx%ld", mr.left, mr.top, mr.right - mr.left,
        mr.bottom - mr.top);
}

void Toggle(HWND h, const char* why) {
    if (g_inToggle) return;
    g_inToggle = true;
    if (g_windowed < 0) InterlockedExchange(&g_windowed, LooksFullscreen(h) ? 0 : 1);
    Log("Toggle (%s), currently %s", why, g_windowed ? "windowed" : "fullscreen");
    if (g_windowed) GoFullscreen(h);
    else GoWindowed(h);
    g_inToggle = false;
}

// Posted to the window: wp 1 / 2 = StartMode (watcher); from ConvictionReload: wp 3 = the windowed
// size / position (lp = 1) or frame changed, wp 4 = the mod was switched back on.
const UINT WM_CW_APPLY = WM_APP + 0x3C1;

// INI reload while windowed: put the window at its (new) size / position and frame.
void ReapplyWindowed(HWND h) {
    if (g_inToggle || IsIconic(h)) return;
    g_inToggle = true;
    if (IsZoomed(h)) {
        g_zoomOp = true;
        ShowWindow(h, SW_RESTORE);
        g_zoomOp = false;
    }
    g_haveZoomRect = false;
    Log("Re-applying the windowed size / position from the INI");
    GoWindowed(h);
    g_inToggle = false;
}

LRESULT CALLBACK SubProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    WNDPROC orig = g_orig;
    if (!g_enabled && msg != WM_CW_APPLY)
        return g_unicode ? CallWindowProcW(orig, h, msg, wp, lp) : CallWindowProcA(orig, h, msg, wp, lp);
    switch (msg) {
    case WM_SYSKEYDOWN:
        if (g_s.altEnter && wp == VK_RETURN && (lp & (1 << 29))) {
            if (!(lp & (1 << 30))) Toggle(h, "Alt+Enter");
            return 0;
        }
        break;
    case WM_SYSKEYUP:
        if (g_s.altEnter && wp == VK_RETURN) return 0;
        break;
    case WM_SYSCHAR:
        if (g_s.altEnter && wp == '\r') return 0;
        break;
    case WM_KEYDOWN:
        if (g_s.f11 && wp == VK_F11) {
            if (!(lp & (1 << 30))) Toggle(h, "F11");
            return 0;
        }
        break;
    case WM_KEYUP:
        if (g_s.f11 && wp == VK_F11) return 0;
        break;
    // While windowed, FusionFix or the game's resize can put the window back at the top of the
    // screen and strip the caption. Keep our position and caption.
    case WM_STYLECHANGING:
        if (g_windowed == 1 && wp == (WPARAM)GWL_STYLE && lp) {
            STYLESTRUCT* ss = (STYLESTRUCT*)lp;
            DWORD want = (ss->styleNew & ~(WS_POPUP | WS_MAXIMIZE)) | WindowedStyle();
            if (!g_s.resizable) want &= ~WS_THICKFRAME;
            if (IsZoomed(h)) want |= WS_MAXIMIZE;
            if (want != ss->styleNew) {
                Log("Kept windowed style (asked %08lX, kept %08lX)", ss->styleNew, want);
                ss->styleNew = want;
            }
        }
        break;
    case WM_ENTERSIZEMOVE:
        g_userMove = true;
        break;
    case WM_EXITSIZEMOVE:
        g_userMove = false;
        if (g_windowed == 1 && !IsIconic(h)) {
            RECT wr;
            if (GetWindowRect(h, &wr)) g_winRect = wr;
        }
        break;
    case WM_WINDOWPOSCHANGING:
        if (g_windowed == 1 && g_haveWinRect && !g_userMove && !g_zoomOp && lp && !IsIconic(h) &&
            (!IsZoomed(h) || g_haveZoomRect)) {
            WINDOWPOS* p = (WINDOWPOS*)lp;
            const RECT& r = IsZoomed(h) ? g_zoomRect : g_winRect;
            bool changed = false;
            if (!(p->flags & SWP_NOMOVE) && p->x > -30000 && (p->x != r.left || p->y != r.top)) {
                p->x = r.left;
                p->y = r.top;
                changed = true;
            }
            if (!(p->flags & SWP_NOSIZE) && p->x > -30000 &&
                (p->cx != r.right - r.left || p->cy != r.bottom - r.top)) {
                p->cx = r.right - r.left;
                p->cy = r.bottom - r.top;
                changed = true;
            }
            if (changed) Log("Kept windowed rect %ld,%ld %ldx%ld", r.left, r.top, r.right - r.left, r.bottom - r.top);
        }
        break;
    // Title bar: give the clicks / drags / buttons straight to Windows while windowed, so the
    // game's procedure can't swallow them.
    case WM_NCHITTEST:
    case WM_NCLBUTTONDOWN:
    case WM_NCLBUTTONUP:
    case WM_NCLBUTTONDBLCLK:
    case WM_NCRBUTTONDOWN:
    case WM_NCRBUTTONUP:
    case WM_NCMOUSEMOVE:
        if (g_windowed == 1) {
            if (msg == WM_NCLBUTTONDOWN && g_realClip) g_realClip(nullptr);
            return g_unicode ? DefWindowProcW(h, msg, wp, lp) : DefWindowProcA(h, msg, wp, lp);
        }
        break;
    case WM_SYSCOMMAND:
        if (g_windowed == 1) {
            UINT cmd = (UINT)(wp & 0xFFF0);
            if (cmd == SC_MOVE || cmd == SC_SIZE || cmd == SC_MINIMIZE || cmd == SC_MAXIMIZE ||
                cmd == SC_RESTORE) {
                bool zoom = cmd == SC_MAXIMIZE || (cmd == SC_RESTORE && IsZoomed(h));
                if (zoom) g_zoomOp = true;
                LRESULT res = g_unicode ? DefWindowProcW(h, msg, wp, lp) : DefWindowProcA(h, msg, wp, lp);
                if (zoom) {
                    g_zoomOp = false;
                    g_haveZoomRect = IsZoomed(h) && GetWindowRect(h, &g_zoomRect);
                    RECT cr;
                    GetClientRect(h, &cr);
                    Log("%s: client %ldx%ld", g_haveZoomRect ? "Maximized" : "Restored", cr.right, cr.bottom);
                }
                return res;
            }
        }
        break;
    case WM_CW_APPLY:
        if (wp == 3) {
            if (lp) g_haveWinRect = false;  // the next switch to windowed uses the INI size / position
            if (g_enabled && g_windowed == 1) ReapplyWindowed(h);
            return 0;
        }
        if (wp == 4) {
            // Switched back on: the window may have changed while the mod was off, so look again.
            if (!g_enabled || IsIconic(h)) return 0;
            bool full = LooksFullscreen(h);
            InterlockedExchange(&g_windowed, full ? 0 : 1);
            g_haveZoomRect = !full && IsZoomed(h) && GetWindowRect(h, &g_zoomRect);
            if (!full && !IsZoomed(h)) g_haveWinRect = GetWindowRect(h, &g_winRect) != 0;
            Log("Enabled again; window is %s", full ? "fullscreen" : "windowed");
            return 0;
        }
        if (!g_enabled) return 0;
        if (wp == 1 && g_windowed != 0) {
            InterlockedExchange(&g_windowed, 1);
            Toggle(h, "StartMode=1");
        } else if (wp == 2 && g_windowed != 1) {
            InterlockedExchange(&g_windowed, 0);
            Toggle(h, "StartMode=2");
        }
        return 0;
    }
    return g_unicode ? CallWindowProcW(orig, h, msg, wp, lp) : CallWindowProcA(orig, h, msg, wp, lp);
}

struct FindCtx {
    DWORD pid;
    HWND found;
};

BOOL CALLBACK EnumProc(HWND h, LPARAM lp) {
    FindCtx* c = (FindCtx*)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != c->pid) return TRUE;
    char cls[64];
    if (GetClassNameA(h, cls, sizeof(cls)) && _stricmp(cls, kClass) == 0 && IsWindowVisible(h)) {
        c->found = h;
        return FALSE;
    }
    return TRUE;
}

DWORD WINAPI Watcher(LPVOID) {
    bool applied = false;
    for (;;) {
        Sleep(!g_hwnd ? 250 : (g_windowed == 1 ? 100 : 1000));
        if (g_enabled && g_hwnd && g_windowed == 1 && GetForegroundWindow() == g_hwnd && CursorShowing()) {
            RECT clip, vs{GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN), 0, 0};
            vs.right = vs.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
            vs.bottom = vs.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
            if (GetClipCursor(&clip) && !EqualRect(&clip, &vs)) ClipCursor(nullptr);
        }
        if (g_hwnd && !IsWindow(g_hwnd)) {
            Log("Window %p destroyed", g_hwnd);
            g_hwnd = nullptr;
            g_orig = nullptr;
            InterlockedExchange(&g_windowed, -1);
        }
        if (!g_hwnd) {
            FindCtx c{GetCurrentProcessId(), nullptr};
            EnumWindows(EnumProc, (LPARAM)&c);
            if (!c.found) continue;
            g_unicode = IsWindowUnicode(c.found) != 0;
            // Store the previous procedure before swapping (messages can arrive at once). If another
            // mod (ConvictionRPC) subclassed in between, the swap returns its procedure: chain to it.
            WNDPROC prev = (WNDPROC)GetLongPtr(c.found, GWLP_WNDPROC);
            g_orig = prev;
            g_hwnd = c.found;
            WNDPROC was = (WNDPROC)SetLongPtr(c.found, GWLP_WNDPROC, (LONG_PTR)SubProc);
            if (was && was != prev) g_orig = prev = was;
            RECT wr;
            GetWindowRect(c.found, &wr);
            LONG style = (LONG)GetLongPtr(c.found, GWL_STYLE);
            static bool s_iat = false;
            if (!s_iat) {
                s_iat = true;
                HookClipIat();
            }
            Log("Subclassed window %p (%s), proc %p, rect %ld,%ld %ldx%ld, style %08lX, %s", c.found,
                g_unicode ? "W" : "A", prev, wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top,
                style, LooksFullscreen(c.found) ? "looks fullscreen" : "looks windowed");
            if (!applied && g_enabled && (g_s.startMode == 1 || g_s.startMode == 2)) {
                applied = true;
                Sleep(500);
                PostMessageA(c.found, WM_CW_APPLY, (WPARAM)g_s.startMode, 0);
            }
            continue;
        }
        // Another mod (FusionFix) subclasses after us and calls through to SubProc, so we stay in
        // the chain. Never subclass again on top: its saved "previous" proc is SubProc, and
        // SubProc -> it -> SubProc would loop forever (that froze the game at start-up).
        static WNDPROC s_lastSeen = nullptr;
        WNDPROC cur = (WNDPROC)GetLongPtr(g_hwnd, GWLP_WNDPROC);
        if (cur != SubProc && cur != s_lastSeen) {
            s_lastSeen = cur;
            Log("Window procedure now %p (subclassed above us, still chained)", cur);
        }
    }
}

}  // namespace

// Re-reads this mod's INI and applies every setting that can change while the game runs.
// Called by Conviction.Sync on the game thread whenever the INI changes. Returns 1.
// AltEnter / F11 / Enable are read on every message. A new size, position or Resizable is posted to
// the window: applied at once while windowed, otherwise on the next switch to windowed. StartMode
// only acts when the window first appears.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    Settings old = g_s;
    bool wasEnabled = g_enabled;
    LoadSettings(false);
    Log("Settings reloaded (Conviction.Sync): Enable=%d AltEnter=%d F11=%d StartMode=%d Width=%d Height=%d "
        "Scale=%.2f X=%d Y=%d Resizable=%d",
        g_enabled, g_s.altEnter, g_s.f11, g_s.startMode, g_s.width, g_s.height, g_s.scale, g_s.posX, g_s.posY,
        g_s.resizable);
    HWND h = g_hwnd;
    if (!h) return 1;
    bool place = old.width != g_s.width || old.height != g_s.height || old.scale != g_s.scale ||
                 old.posX != g_s.posX || old.posY != g_s.posY;
    if (g_enabled && !wasEnabled) PostMessageA(h, WM_CW_APPLY, 4, 0);
    if (place || old.resizable != g_s.resizable) PostMessageA(h, WM_CW_APPLY, 3, place ? 1 : 0);
    return 1;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);
    InitializeCriticalSection(&g_logLock);
    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    snprintf(g_ini, sizeof(g_ini), "%s\\ConvictionWindowed.ini", g_dir);
    if (GetPrivateProfileIntA("Windowed", "Log", 1, g_ini) != 0) {
        g_log = OpenLog(g_dir, "ConvictionWindowed");
    }
    Log("ConvictionWindowed loaded");
    LoadSettings(true);  // Enable=0 still installs everything; it all passes through until switched on
    if (HANDLE h = CreateThread(nullptr, 0, Watcher, nullptr, 0, nullptr)) CloseHandle(h);
    return TRUE;
}
