// ConvictionWindowed - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, 32-bit).
// Alt+Enter / F11 toggle between borderless fullscreen and a normal window, without ever asking
// the D3D9 device for exclusive fullscreen. That makes the toggle work under DXVK (and when
// another mod forces the device windowed in SetRes, so the game's own Alt+Enter ->
// "ToggleFullscreen" path does nothing useful there).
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
//
// Game hooks (Conviction_game.exe 1.04, retail or Ubisoft Connect 2015: addresses here are retail, the
// Ubisoft Connect ones are in kUbi; any other exe gets none of them. Each anchor-checked). Installed in
// DllMain, passing through while off:
//   AnyAspect         0x8F1CDE jz -> jmp: windowed WM_SIZE no longer forces height = width * 9/16
//   Borderless        UD3DRenderDevice::SetRes (vt 0xF4979C +0x64): an exclusive-fullscreen request
//                     becomes a windowed device, and the window goes borderless at monitor size
//   ImmediatePresent  mid 0x46ED09 in SetRes: a windowed device with the game's VSync off presents
//                     IMMEDIATE (not at the desktop refresh)
//   CaptureMouse      after UWindowsViewport::SetFocus 0x8F185D: windowed, capture the mouse on
//                     focus (vtbl+0xB0 (1,1,0)) and release it on focus loss (0,0,0), as fullscreen does
//   ConfineCursor     the ClipCursor hook keeps the game's clip only while focused
//   FPSLimit          mid 0x42CF46 in the main loop: [ebp-24h], the minimum frame time of the
//                     non-lockstep path. The co-op SyncSim path (0x42CF7E) never reads it, so co-op
//                     ticks are untouched (and so is anything else that renders in that path).
//   PauseOnFocusLoss  UGameEngine::Tick (vt 0x10B7FEC +0x5C, chained): GameInfo pause 0x7F31EE when
//                     minimised / unfocused, unpause on return if we paused. Never while networked.
//   DpiAware          per-monitor DPI awareness, set in DllMain before the window exists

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
// Game addresses per exe build
// ---------------------------------------------------------------------------------------------
struct Addr {
    DWORD clipIat;                // IAT slot USER32!ClipCursor
    DWORD aspectAnchor, aspectAt; // windowed WM_SIZE 16:9 check, its jz
    DWORD vtRender, fnSetRes;     // UD3DRenderDevice vtable (+0x64 SetRes)
    DWORD present, presentRet;    // "mov [pp.PresentationInterval], eax" in SetRes
    const char* presentSig;
    DWORD pp, ppInterval;         // D3DPRESENT_PARAMETERS, its PresentationInterval
    DWORD setFocus;               // UWindowsViewport::SetFocus
    DWORD vtViewport, fnIsFullscreen, fnCapture;  // UWindowsViewport vtable +0x8C / +0xB0
    DWORD limit, limitRet;        // main loop frame-time site
    DWORD vtEngine, fnTick, fnPause, netSession;
};
const Addr kRetail = {0xF298D8, 0x8F1CD8, 0x8F1CDE, 0xF4979C, 0x46E8C7, 0x46ED09, 0x46ED0E,
                      "A3 68 DB 41 01 83 BE 2C 01 00 00 00", 0x141DB40, 0x141DB68, 0x8F185D,
                      0x10EAB3C, 0x8EFD1F, 0x8F04A1, 0x42CF46, 0x42CF4C, 0x10B7FEC, 0x79F0D9, 0x7F31EE, 0x142DFC4};
const Addr kUbi = {0xF298E4, 0x8F22DF, 0x8F22E5, 0xF497EC, 0x46EE7B, 0x46F2BD, 0x46F2C2,
                   "A3 28 EC 41 01 83 BE 2C 01 00 00 00", 0x141EC00, 0x141EC28, 0x8F1E64,
                   0x10EAB14, 0x8F0326, 0x8F0AA8, 0x42D818, 0x42D81E, 0x10B8044, 0x79F601, 0x7F3681, 0x142F084};
const Addr kSteam = {scc::VA(0, 0xF298E4), scc::VA(0, 0x8F22DF), scc::VA(0, 0x8F22E5), scc::VA(0, 0xF497EC), scc::VA(0, 0x46EE7B), scc::VA(0, 0x46F2BD), scc::VA(0, 0x46F2C2),
                   "A3 28 EC 41 01 83 BE 2C 01 00 00 00", scc::VA(0, 0x141EC00), scc::VA(0, 0x141EC28), scc::VA(0, 0x8F1E64),
                   scc::VA(0, 0x10EAB14), scc::VA(0, 0x8F0326), scc::VA(0, 0x8F0AA8), scc::VA(0, 0x42D818), scc::VA(0, 0x42D81E), scc::VA(0, 0x10B8044), scc::VA(0, 0x79F601), scc::VA(0, 0x7F3681), scc::VA(0, 0x142F084)};
const Addr* g_a = &kRetail;   // set in DllMain (InstallGame) for the running build

// ---------------------------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------------------------
struct Settings {
    bool altEnter = true;
    bool f11 = true;
    int startMode = 0;      // 0 = leave the window as the game (or another mod) made it, 1 = fullscreen, 2 = windowed
    int width = 0;          // windowed client size; 0 = Scale * monitor size
    int height = 0;
    float scale = 0.75f;
    int posX = -100000;     // windowed position (window top-left); -100000 = centred
    int posY = -100000;
    bool resizable = false;
    bool topmostFix = true; // drop WS_EX_TOPMOST when windowed
    bool anyAspect = true;  // [Display]
    bool borderless = true;
    bool immediate = true;
    bool dpiAware = true;
    int fpsLimit = 0;       // 0 = the game's MaxFPS, -1 = monitor refresh, else 30..1000
    bool capture = true;    // [Focus]
    bool confine = true;
    int pause = 1;          // 0 never, 1 minimised, 2 focus lost
} g_s;
volatile bool g_enabled = true;  // [Windowed] Enable; off = the subclass and hooks pass everything through

void LoadSettings(bool log) {
    g_enabled = GetPrivateProfileIntA("Windowed", "Enable", 1, g_ini) != 0;
    g_s.altEnter = GetPrivateProfileIntA("Windowed", "AltEnter", 1, g_ini) != 0;
    g_s.f11 = GetPrivateProfileIntA("Windowed", "F11", 1, g_ini) != 0;
    g_s.startMode = GetPrivateProfileIntA("Windowed", "StartMode", 1, g_ini);
    g_s.width = GetPrivateProfileIntA("Windowed", "Width", 0, g_ini);
    g_s.height = GetPrivateProfileIntA("Windowed", "Height", 0, g_ini);
    g_s.scale = ReadFloat("Windowed", "Scale", 0.75f);
    if (g_s.scale < 0.2f) g_s.scale = 0.2f;
    if (g_s.scale > 1.0f) g_s.scale = 1.0f;
    // Blank = centred (GetPrivateProfileInt would turn a blank value into 0).
    g_s.posX = (int)ReadFloat("Windowed", "X", -100000.0f);
    g_s.posY = (int)ReadFloat("Windowed", "Y", -100000.0f);
    g_s.resizable = GetPrivateProfileIntA("Windowed", "Resizable", 0, g_ini) != 0;
    g_s.anyAspect = GetPrivateProfileIntA("Display", "AnyAspect", 1, g_ini) != 0;
    g_s.borderless = GetPrivateProfileIntA("Display", "Borderless", 1, g_ini) != 0;
    g_s.immediate = GetPrivateProfileIntA("Display", "ImmediatePresent", 1, g_ini) != 0;
    g_s.dpiAware = GetPrivateProfileIntA("Display", "DpiAware", 1, g_ini) != 0;
    g_s.fpsLimit = GetPrivateProfileIntA("Display", "FPSLimit", 0, g_ini);
    if (g_s.fpsLimit < -1) g_s.fpsLimit = -1;
    if (g_s.fpsLimit > 0 && g_s.fpsLimit < 30) g_s.fpsLimit = 30;
    if (g_s.fpsLimit > 1000) g_s.fpsLimit = 1000;
    g_s.capture = GetPrivateProfileIntA("Focus", "CaptureMouse", 1, g_ini) != 0;
    g_s.confine = GetPrivateProfileIntA("Focus", "ConfineCursor", 1, g_ini) != 0;
    g_s.pause = GetPrivateProfileIntA("Focus", "PauseOnFocusLoss", 1, g_ini);
    if (g_s.pause < 0 || g_s.pause > 2) g_s.pause = 1;
    if (log)
        Log("Settings: Enable=%d AltEnter=%d F11=%d StartMode=%d Width=%d Height=%d Scale=%.2f X=%d Y=%d Resizable=%d "
            "AnyAspect=%d Borderless=%d ImmediatePresent=%d DpiAware=%d FPSLimit=%d CaptureMouse=%d ConfineCursor=%d "
            "PauseOnFocusLoss=%d",
            g_enabled, g_s.altEnter, g_s.f11, g_s.startMode, g_s.width, g_s.height, g_s.scale, g_s.posX, g_s.posY,
            g_s.resizable, g_s.anyAspect, g_s.borderless, g_s.immediate, g_s.dpiAware, g_s.fpsLimit, g_s.capture,
            g_s.confine, g_s.pause);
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

bool CursorShowing() {
    CURSORINFO ci{sizeof(ci)};
    return GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING);
}

// ConfineCursor: the game's clip is kept only while focused (and only in play, cursor hidden).
BOOL WINAPI HookClipCursor(const RECT* r) {
    if (r && g_enabled && g_windowed == 1 &&
        (CursorShowing() || !g_s.confine || !scc::GameIsForeground()))
        r = nullptr;
    return g_realClip(r);
}

void HookClipIat() {
    const DWORD kClipIat = g_a->clipIat;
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
    g_realClip = (ClipCursor_t)*slot;  // may already be another mod's wrapper: chain it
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
// size / position (lp = 1) or frame changed, wp 4 = the mod was switched back on; from SetRes:
// wp 5 = go borderless (the game asked for fullscreen), wp 6 = the game made its window windowed.
const UINT WM_CW_APPLY = WM_APP + 0x3C1;
volatile LONG g_wantBorderless = 0;  // SetRes asked before the window was found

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
    // While windowed, another mod (SetWindowPos IAT hook / its own subclass) and the game's resize
    // put the window back at the top of the screen and strip the caption. Keep ours instead.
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
        if (wp == 4 || wp == 6) {
            // Switched back on, or the game resized its window: look again.
            if (!g_enabled || IsIconic(h)) return 0;
            bool full = LooksFullscreen(h);
            InterlockedExchange(&g_windowed, full ? 0 : 1);
            g_haveZoomRect = !full && IsZoomed(h) && GetWindowRect(h, &g_zoomRect);
            if (!full && !IsZoomed(h)) g_haveWinRect = GetWindowRect(h, &g_winRect) != 0;
            Log("%s; window is %s", wp == 4 ? "Enabled again" : "Game set a windowed mode", full ? "fullscreen" : "windowed");
            return 0;
        }
        if (!g_enabled) return 0;
        if (wp == 5) {
            InterlockedExchange(&g_wantBorderless, 0);
            if (g_windowed != 0 && !g_inToggle) {
                g_inToggle = true;
                Log("Game asked for fullscreen: borderless instead");
                GoFullscreen(h);
                g_inToggle = false;
            }
            return 0;
        }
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

// ---------------------------------------------------------------------------------------------
// Game hooks (retail 1.04 / Ubisoft Connect 2015; addresses in comments are retail)
// ---------------------------------------------------------------------------------------------
// A known exe build at 0x400000.
bool KnownExe() {
    return reinterpret_cast<DWORD>(GetModuleHandleA(nullptr)) == 0x400000 && scc::GameBuild() != scc::BUILD_UNKNOWN;
}

bool InExe(DWORD a) {
    return a >= 0x400000 && a < 0x400000 + scc::GameImageSize();
}

// jmp rel32 at `at`, NOP-padded to n bytes (n <= 8).
bool JmpPatch(DWORD at, const void* to, int n) {
    BYTE b[8];
    b[0] = 0xE9;
    *reinterpret_cast<DWORD*>(b + 1) = reinterpret_cast<DWORD>(to) - (at + 5);
    for (int i = 5; i < n; ++i) b[i] = 0x90;
    return scc::WriteCodeAtomic(at, b, n);
}

// Wraps vt + slot: the expected exe function (anchor-checked), or another plugin's wrapper (chained).
bool WrapSlot(DWORD vt, DWORD slot, DWORD fn, const char* anchor, void* hook, void** orig, const char* what) {
    scc::PatchLock lock;
    DWORD cur = reinterpret_cast<const DWORD*>(vt)[slot / 4];
    if (cur == fn ? !scc::CheckBytes(fn, anchor) : InExe(cur)) {
        Log("%s: slot %08lX holds %08lX, expected %08lX; off", what, vt + slot, cur, fn);
        return false;
    }
    *orig = reinterpret_cast<void*>(cur);
    if (!scc::PatchSlot(vt, slot, hook)) return false;
    if (cur != fn) Log("%s: slot already wrapped by another plugin (%08lX), chained", what, cur);
    return true;
}

// AnyAspect: one byte (0x8F1CDE), switched live.
int g_aspect = -1;  // -1 unavailable, 0 game's, 1 ours

void ApplyAspect() {
    bool want = g_enabled && g_s.anyAspect;
    if (g_aspect < 0 || want == (g_aspect == 1)) return;
    BYTE b = want ? 0xEB : 0x74;
    if (scc::WriteCodeAtomic(g_a->aspectAt, &b, 1)) g_aspect = want ? 1 : 0;
}

// Borderless: SetRes(device, viewport, w, h, fullscreen (-1 keep), a6), ret 0x14.
using SetResFn = int(__fastcall*)(void*, void*, void*, int, int, int, int);
SetResFn g_origSetRes;

int __fastcall Hook_SetRes(void* dev, void* edx, void* vp, int w, int h, int fs, int a6) {
    if (g_enabled && g_s.borderless && fs == 1) {
        Log("SetRes %dx%d fullscreen -> windowed device, borderless window", w, h);
        fs = 0;
        InterlockedExchange(&g_wantBorderless, 1);
        if (HWND hw = g_hwnd) PostMessageA(hw, WM_CW_APPLY, 5, 0);
    } else if (g_enabled && fs == 0 && g_windowed == 0) {
        if (HWND hw = g_hwnd) PostMessageA(hw, WM_CW_APPLY, 6, 0);
    }
    return g_origSetRes(dev, edx, vp, w, h, fs, a6);
}

// ImmediatePresent: edi = D3DPRESENT_PARAMETERS (0x141DB40), esi = device. Replaces
// "mov [141DB68h], eax" (5 bytes). The addresses are set for the running build in InstallGame.
volatile LONG g_immediate = 0;
DWORD g_presentRet = 0x46ED0E;
DWORD g_ppInterval = 0x141DB68, g_ppBase = 0x141DB40;

__declspec(naked) void Stub_Present() {
    __asm {
        push edx
        mov edx, g_ppInterval
        mov [edx], eax
        pop edx
        cmp dword ptr [g_immediate], 0
        je done
        cmp edi, g_ppBase
        jne done
        cmp dword ptr [edi + 0x20], 0  // Windowed
        je done
        cmp dword ptr [esi + 0x90], 0  // the game's VSync
        jne done
        mov dword ptr [edi + 0x34], 0x80000000  // D3DPRESENT_INTERVAL_IMMEDIATE
    done:
        jmp dword ptr [g_presentRet]
    }
}

// FPSLimit: float bits of 1 / limit, 0 = the game's value. Replaces "fst [ebp-30h]; fsub [ebp-38h]".
volatile DWORD g_limitBits = 0;
DWORD g_limitSaved = 0;
LONG g_limitHave = 0;
DWORD g_limitRet = 0x42CF4C;

__declspec(naked) void Stub_Limit() {
    __asm {
        mov eax, g_limitBits  // eax is free here (reloaded at 0x42CF66)
        test eax, eax
        jz restore
        cmp dword ptr [g_limitHave], 0
        jne set
        push eax
        mov eax, [ebp - 0x24]
        mov g_limitSaved, eax
        mov dword ptr [g_limitHave], 1
        pop eax
    set:
        mov [ebp - 0x24], eax
        jmp tail
    restore:
        cmp dword ptr [g_limitHave], 0
        je tail
        mov eax, g_limitSaved
        mov [ebp - 0x24], eax
        mov dword ptr [g_limitHave], 0
    tail:
        fst qword ptr [ebp - 0x30]
        fsub qword ptr [ebp - 0x38]
        jmp dword ptr [g_limitRet]
    }
}

int MonitorHz(HWND h) {
    MONITORINFOEXA mi;
    mi.cbSize = sizeof(mi);
    DEVMODEA dm{};
    dm.dmSize = sizeof(dm);
    HMONITOR m = h ? MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST) : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (m && GetMonitorInfoA(m, &mi) && EnumDisplaySettingsA(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
        dm.dmDisplayFrequency > 1)
        return (int)dm.dmDisplayFrequency;
    return 0;
}

bool g_game = false;  // the game hooks are in

// Live: limiter, IMMEDIATE flag (next SetRes), aspect byte.
void ApplyGame() {
    if (!g_game) return;
    int fps = g_s.fpsLimit < 0 ? (g_hwnd ? MonitorHz(g_hwnd) : 0) : g_s.fpsLimit;  // refresh: once the window exists
    float iv = g_enabled && fps > 0 ? 1.0f / (float)fps : 0.0f;
    DWORD bits;
    memcpy(&bits, &iv, 4);
    g_limitBits = bits;
    InterlockedExchange(&g_immediate, g_enabled && g_s.immediate ? 1 : 0);
    ApplyAspect();
}

// CaptureMouse: after SetFocus(vp, focus), ret 4. Vanilla captures only when fullscreen.
using SetFocusFn = void(__fastcall*)(BYTE*, void*, int);
using VpIntFn = int(__fastcall*)(BYTE*, void*);
using CaptureFn = void(__fastcall*)(BYTE*, void*, int, int, int);
SetFocusFn g_origSetFocus;

void __fastcall Hook_SetFocus(BYTE* vp, void* edx, int focus) {
    g_origSetFocus(vp, edx, focus);
    if (!g_enabled || !g_s.capture) return;
    __try {
        const DWORD* vt = *reinterpret_cast<DWORD**>(vp);
        if (reinterpret_cast<VpIntFn>(vt[0x8C / 4])(vp, nullptr)) return;  // fullscreen: the game does it
        int captured = *reinterpret_cast<int*>(vp + 0x40C);
        if (focus && !captured) reinterpret_cast<CaptureFn>(vt[0xB0 / 4])(vp, nullptr, 1, 1, 0);
        else if (!focus && captured) reinterpret_cast<CaptureFn>(vt[0xB0 / 4])(vp, nullptr, 0, 0, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// PauseOnFocusLoss (solo): GameInfo::Pause(paused, controller, input, sound), ret 0x10.
using TickFn = void(__fastcall*)(BYTE*, void*, float);
using PauseFn = int(__fastcall*)(BYTE*, void*, int, void*, int, int);
// UGameEngine vtable 0x10B7FEC +0x5C Tick 0x79F0D9, GameInfo pause 0x7F31EE (g_a for the build).
const DWORD SLOT_Tick = 0x5C;
TickFn g_origTick;
BYTE* g_pausedGi = nullptr;  // the GameInfo we paused
void* g_pausedBy = nullptr;  // the controller we paused with

bool Networked() {
    __try {
        return *reinterpret_cast<volatile DWORD*>(g_a->netSession) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

// engine -> level -> LevelInfo (actor 0) -> GameInfo; engine -> client -> viewport 0 -> controller.
bool FindGame(BYTE* eng, BYTE** gi, BYTE** li, void** ctrl) {
    __try {
        BYTE* level = *reinterpret_cast<BYTE**>(eng + 0x19C);
        if (!level) return false;
        BYTE** actors = *reinterpret_cast<BYTE***>(level + 0x28);
        if (!actors || *reinterpret_cast<int*>(level + 0x2C) < 1 || !actors[0]) return false;
        BYTE* L = actors[0];
        BYTE* G = *reinterpret_cast<BYTE**>(L + 0x7FC);
        if (!G || *reinterpret_cast<BYTE**>(G + 0x130) != L) return false;
        BYTE* client = *reinterpret_cast<BYTE**>(eng + 0x44);
        if (!client) return false;
        BYTE** vps = *reinterpret_cast<BYTE***>(client + 0x2C);
        if (!vps || *reinterpret_cast<int*>(client + 0x30) < 1 || !vps[0]) return false;
        void* c = *reinterpret_cast<void**>(vps[0] + 0x30);
        if (!c) return false;
        *gi = G;
        *li = L;
        *ctrl = c;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void PauseTick(BYTE* eng) {
    HWND h = g_hwnd;
    int mode = g_enabled ? g_s.pause : 0;
    bool want = mode && h && !Networked() && (IsIconic(h) || (mode == 2 && !scc::GameIsForeground()));
    if (want == (g_pausedGi != nullptr)) return;
    BYTE *gi, *li;
    void* ctrl;
    if (!FindGame(eng, &gi, &li, &ctrl)) {
        g_pausedGi = nullptr;  // level gone: nothing of ours is paused any more
        return;
    }
    auto pause = reinterpret_cast<PauseFn>(g_a->fnPause);
    __try {
        if (want) {
            if (*reinterpret_cast<void**>(li + 0x6D0)) return;  // already paused (menu, cutscene...)
            pause(gi, nullptr, 1, ctrl, 1, 1);
            g_pausedGi = gi;
            g_pausedBy = ctrl;
            Log("Paused (%s)", IsIconic(h) ? "minimised" : "focus lost");
        } else {
            if (gi == g_pausedGi && *reinterpret_cast<void**>(li + 0x6D0) == g_pausedBy) {
                pause(gi, nullptr, 0, nullptr, 1, 1);
                Log("Unpaused");
            }
            g_pausedGi = nullptr;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_pausedGi = nullptr;
    }
}

void __fastcall Hook_Tick(BYTE* eng, void* edx, float dt) {
    PauseTick(eng);
    g_origTick(eng, edx, dt);
}

void* MakeTrampoline(DWORD target, size_t n) {
    auto t = static_cast<BYTE*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!t) return nullptr;
    memcpy(t, reinterpret_cast<void*>(target), n);
    t[n] = 0xE9;
    *reinterpret_cast<DWORD*>(t + n + 1) = (target + n) - reinterpret_cast<DWORD>(t + n + 5);
    FlushInstructionCache(GetCurrentProcess(), t, 32);
    return t;
}

void SetDpiAware() {
    HMODULE u = GetModuleHandleA("user32.dll");
    using CtxFn = BOOL(WINAPI*)(HANDLE);
    using OldFn = BOOL(WINAPI*)();
    auto ctx = u ? reinterpret_cast<CtxFn>(reinterpret_cast<void*>(GetProcAddress(u, "SetProcessDpiAwarenessContext"))) : nullptr;
    if (ctx && ctx(reinterpret_cast<HANDLE>(-4))) {  // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
        Log("DPI aware (per monitor)");
        return;
    }
    DWORD err = GetLastError();
    auto old = u ? reinterpret_cast<OldFn>(reinterpret_cast<void*>(GetProcAddress(u, "SetProcessDPIAware"))) : nullptr;
    if (old && old()) Log("DPI aware (system; per-monitor failed, error %lu)", err);
    else Log("DPI awareness not set (error %lu; set elsewhere already?)", err);
}

// DllMain, before WinMain: every hook passes through until its setting is on.
void InstallGame() {
    if (!KnownExe()) {
        Log("Game hooks: unknown game build, skipped");
        return;
    }
    Log("Game build: %s", scc::BuildName(scc::GameBuild()));
    if (g_enabled && g_s.dpiAware) SetDpiAware();
    const Addr& a = *g_a;
    g_presentRet = a.presentRet;
    g_ppInterval = a.ppInterval;
    g_ppBase = a.pp;
    g_limitRet = a.limitRet;
    scc::PatchLock lock;
    char done[256] = "";
    auto add = [&](const char* what, bool ok) {
        strncat_s(done, ok ? " " : " !", _TRUNCATE);
        strncat_s(done, what, _TRUNCATE);
    };
    // AnyAspect
    bool ok = scc::CheckBytes(a.aspectAnchor, "39 B3 9C 01 00 00 74 0E 8B C7 6B C0 09 99 83 E2 0F 03 C2 C1 F8 04");
    if (ok) g_aspect = 0;
    add("AnyAspect", ok);
    // Borderless
    ok = WrapSlot(a.vtRender, 0x64, a.fnSetRes, "55 8B EC 83 EC 40 53 56 83 C8 FF", reinterpret_cast<void*>(&Hook_SetRes),
                  reinterpret_cast<void**>(&g_origSetRes), "SetRes");
    add("Borderless", ok);
    // ImmediatePresent
    ok = scc::CheckBytes(a.present, a.presentSig) && JmpPatch(a.present, &Stub_Present, 5);
    add("ImmediatePresent", ok);
    // CaptureMouse
    ok = scc::CheckBytes(a.setFocus, "53 56 33 C0 33 DB 57 8B 7C 24 10 3B FB 0F 95 C0 8B F1 33 C9 39 9E 14 04 00 00") &&
         *reinterpret_cast<const DWORD*>(a.vtViewport + 0x8C) == a.fnIsFullscreen &&
         *reinterpret_cast<const DWORD*>(a.vtViewport + 0xB0) == a.fnCapture;
    if (ok) {
        g_origSetFocus = reinterpret_cast<SetFocusFn>(MakeTrampoline(a.setFocus, 6));
        ok = g_origSetFocus && JmpPatch(a.setFocus, reinterpret_cast<void*>(&Hook_SetFocus), 6);
    }
    add("CaptureMouse", ok);
    // FPSLimit
    ok = scc::CheckBytes(a.limit, "DD 55 D0 DC 65 C8 8B CF DD 55 B8 D9 5D EC") && JmpPatch(a.limit, &Stub_Limit, 6);
    add("FPSLimit", ok);
    // PauseOnFocusLoss
    ok = scc::CheckBytes(a.fnPause, "55 8B EC 83 7D 08 00 8B 81 30 01 00 00 74 0B 8B 4D 0C 89 88 D0 06 00 00 EB 07 83 A0 D0 06 00 00 00 56 33 F6") &&
         WrapSlot(a.vtEngine, SLOT_Tick, a.fnTick, "55 8D 6C 24 8C 81 EC 0C 01 00 00 53 56 57 33 FF 47 57 8B F1",
                  reinterpret_cast<void*>(&Hook_Tick), reinterpret_cast<void**>(&g_origTick), "Tick");
    add("PauseOnFocusLoss", ok);
    g_game = true;
    ApplyGame();
    Log("Game hooks (! = signature mismatch, off):%s", done);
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
        // ConfineCursor: focus went elsewhere while the game's clip (our client rect) is on.
        if (g_enabled && g_hwnd && g_windowed == 1 && !scc::GameIsForeground()) {
            RECT clip, cr;
            POINT o{0, 0};
            if (GetClipCursor(&clip) && GetClientRect(g_hwnd, &cr) && ClientToScreen(g_hwnd, &o)) {
                OffsetRect(&cr, o.x, o.y);
                if (EqualRect(&clip, &cr)) ClipCursor(nullptr);
            }
        }
        // FPSLimit=-1 follows the monitor the window is on.
        static ULONGLONG s_hzAt = 0;
        if (g_hwnd && g_s.fpsLimit < 0 && GetTickCount64() - s_hzAt >= 2000) {
            s_hzAt = GetTickCount64();
            ApplyGame();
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
            // mod subclassed in between, the swap returns its procedure: chain to it.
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
            if (g_wantBorderless && g_enabled) PostMessageA(c.found, WM_CW_APPLY, 5, 0);
            ApplyGame();
            if (!applied && g_enabled && (g_s.startMode == 1 || g_s.startMode == 2)) {
                applied = true;
                Sleep(500);
                PostMessageA(c.found, WM_CW_APPLY, (WPARAM)g_s.startMode, 0);
            }
            continue;
        }
        // Another mod may subclass after us and calls through to SubProc, so we stay in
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
// only acts when the window first appears. FPSLimit, AnyAspect, CaptureMouse, ConfineCursor,
// Borderless and PauseOnFocusLoss act at once (CaptureMouse / Borderless on the next focus change /
// mode change); ImmediatePresent on the next device reset (window resize or mode change); DpiAware
// only at start.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    Settings old = g_s;
    bool wasEnabled = g_enabled;
    LoadSettings(false);
    ApplyGame();
    Log("Settings reloaded (Conviction.Sync): Enable=%d AltEnter=%d F11=%d StartMode=%d Width=%d Height=%d "
        "Scale=%.2f X=%d Y=%d Resizable=%d AnyAspect=%d Borderless=%d ImmediatePresent=%d FPSLimit=%d "
        "CaptureMouse=%d ConfineCursor=%d PauseOnFocusLoss=%d",
        g_enabled, g_s.altEnter, g_s.f11, g_s.startMode, g_s.width, g_s.height, g_s.scale, g_s.posX, g_s.posY,
        g_s.resizable, g_s.anyAspect, g_s.borderless, g_s.immediate, g_s.fpsLimit, g_s.capture, g_s.confine,
        g_s.pause);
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
    scc::g_pid = GetCurrentProcessId();
    if (scc::IsGameProcess() && scc::UbiLayout()) g_a = scc::GameBuild() == scc::BUILD_STEAM ? &kSteam : &kUbi;
    if (scc::IsGameProcess()) InstallGame();
    if (HANDLE h = CreateThread(nullptr, 0, Watcher, nullptr, 0, nullptr)) CloseHandle(h);
    return TRUE;
}
