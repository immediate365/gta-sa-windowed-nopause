#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

// Global variable for game window
HWND volatile g_gameWnd = NULL;
WNDPROC g_oriWndProc = NULL;
volatile LONG g_subclassed = 0;

// ---------------------------------------------------------------------------
// Settings (windowed-nopause.ini next to the .asi)
// ---------------------------------------------------------------------------
enum WindowMode {
    WINDOWMODE_OFF = 0,        // leave the game's own display mode alone
    WINDOWMODE_WINDOWED = 1,   // bordered window sized to the game resolution
    WINDOWMODE_BORDERLESS = 2  // borderless window covering the whole monitor
};

int g_windowMode = WINDOWMODE_OFF;
bool g_keepAspect = true;              // borderless: black bars instead of stretching
volatile bool g_letterboxFailed = false; // Present refused a target rectangle; stretch instead
UINT g_backBufferWidth = 0, g_backBufferHeight = 0;
char g_logPath[MAX_PATH] = { 0 };
volatile bool g_inWindowApply = false; // true while we resize the window ourselves
bool g_haveWantedPlacement = false;     // set once we've placed the window
LONG_PTR g_wantStyle = 0;
RECT g_wantRect = { 0, 0, 0, 0 };
bool g_userMoving = false;              // user is dragging the window by its title bar

void Log(const char* fmt, ...) {
    if (!g_logPath[0]) return;
    FILE* f = NULL;
    if (fopen_s(&f, g_logPath, "a") != 0 || !f) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(f, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list args;
    va_start(args, fmt);
    vfprintf(f, fmt, args);
    va_end(args);
    fputc('\n', f);
    fclose(f);
}

// Log when we block the game from changing its window (first few times only)
void LogEnforced(const char* what) {
    static int count = 0;
    if (count < 20) {
        Log("Blocked the game from changing the window %s", what);
        if (++count == 20) Log("(further blocked window changes are not logged)");
    }
}

void LoadSettings(HMODULE hModule) {
    char path[MAX_PATH];
    DWORD len = GetModuleFileNameA(hModule, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return;

    char* dot = strrchr(path, '.');
    char* slash = strrchr(path, '\\');
    if (!dot || (slash && dot < slash)) dot = path + len;

    char iniPath[MAX_PATH];
    size_t baseLen = (size_t)(dot - path);
    if (baseLen + 5 > MAX_PATH) return;
    memcpy(iniPath, path, baseLen);
    strcpy_s(iniPath + baseLen, MAX_PATH - baseLen, ".ini");
    memcpy(g_logPath, path, baseLen);
    strcpy_s(g_logPath + baseLen, MAX_PATH - baseLen, ".log");

    // Start a fresh log each run
    DeleteFileA(g_logPath);

    g_windowMode = (int)GetPrivateProfileIntA("Display", "WindowMode", WINDOWMODE_OFF, iniPath);
    if (g_windowMode < WINDOWMODE_OFF || g_windowMode > WINDOWMODE_BORDERLESS) {
        g_windowMode = WINDOWMODE_OFF;
    }
    g_keepAspect = GetPrivateProfileIntA("Display", "KeepAspectRatio", 1, iniPath) != 0;
    Log("Loaded settings from %s: WindowMode=%d KeepAspectRatio=%d", iniPath, g_windowMode, g_keepAspect);
}

// ---------------------------------------------------------------------------
// Window placement for windowed / borderless mode
// ---------------------------------------------------------------------------
void ApplyWindowMode(HWND hWnd, UINT width, UINT height) {
    if (g_windowMode == WINDOWMODE_OFF || !hWnd) return;

    HMONITOR monitor = MonitorFromWindow(hWnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi = { sizeof(MONITORINFO) };
    if (!GetMonitorInfoA(monitor, &mi)) return;

    LONG_PTR style;
    int x, y, cx, cy;

    if (g_windowMode == WINDOWMODE_BORDERLESS) {
        style = WS_POPUP | WS_VISIBLE;
        x = mi.rcMonitor.left;
        y = mi.rcMonitor.top;
        cx = mi.rcMonitor.right - mi.rcMonitor.left;
        cy = mi.rcMonitor.bottom - mi.rcMonitor.top;
    } else {
        style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE;
        if (width == 0 || height == 0) {
            width = (UINT)(mi.rcWork.right - mi.rcWork.left);
            height = (UINT)(mi.rcWork.bottom - mi.rcWork.top);
        }
        // Size of the title bar and borders
        RECT frame = { 0, 0, 0, 0 };
        AdjustWindowRectEx(&frame, (DWORD)style, FALSE, 0);
        int frameW = frame.right - frame.left;
        int frameH = frame.bottom - frame.top;

        // If the game resolution doesn't fit above the taskbar, shrink both sides by
        // the same factor so the picture keeps its shape (Direct3D scales it down)
        int workW = mi.rcWork.right - mi.rcWork.left;
        int workH = mi.rcWork.bottom - mi.rcWork.top;
        double scale = 1.0;
        double fitW = (double)(workW - frameW) / width;
        double fitH = (double)(workH - frameH) / height;
        if (fitW < scale) scale = fitW;
        if (fitH < scale) scale = fitH;
        if (scale <= 0.0) scale = 1.0;
        int clientW = (int)(width * scale + 0.5);
        int clientH = (int)(height * scale + 0.5);
        if (scale < 1.0) {
            Log("Resolution %ux%u does not fit the screen; window shrunk to %dx%d (%.0f%%)",
                width, height, clientW, clientH, scale * 100.0);
        }

        cx = clientW + frameW;
        cy = clientH + frameH;
        x = mi.rcWork.left + (workW - cx) / 2;
        y = mi.rcWork.top + (workH - cy) / 2;
    }

    // Remember the placement so NewWndProc can hold the window there
    g_wantStyle = style;
    g_wantRect.left = x;
    g_wantRect.top = y;
    g_wantRect.right = x + cx;
    g_wantRect.bottom = y + cy;
    g_haveWantedPlacement = true;

    g_inWindowApply = true;
    SetWindowLongPtrA(hWnd, GWL_STYLE, style);
    LONG_PTR exStyle = GetWindowLongPtrA(hWnd, GWL_EXSTYLE);
    SetWindowLongPtrA(hWnd, GWL_EXSTYLE, exStyle & ~(LONG_PTR)WS_EX_TOPMOST);
    SetWindowPos(hWnd, HWND_NOTOPMOST, x, y, cx, cy, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    g_inWindowApply = false;

    Log("Window set to %s at %d,%d size %dx%d (game resolution %ux%u)",
        g_windowMode == WINDOWMODE_BORDERLESS ? "borderless" : "windowed",
        x, y, cx, cy, width, height);
}

LRESULT CALLBACK NewWndProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    switch (uMsg) {
        // The game thinks it is fullscreen and keeps turning its window back into a
        // screen-sized popup. Hold our style and placement, except while the user
        // drags the window or it is minimized.
        case WM_STYLECHANGING:
            if (g_haveWantedPlacement && !g_inWindowApply) {
                auto ss = (STYLESTRUCT*)lParam;
                if (wParam == GWL_STYLE && ss->styleNew != (DWORD)g_wantStyle) {
                    // keep the minimized/maximized state bits Windows manages itself
                    DWORD keep = ss->styleNew & (WS_MINIMIZE | WS_MAXIMIZE | WS_VISIBLE | WS_DISABLED);
                    ss->styleNew = ((DWORD)g_wantStyle & ~(WS_MINIMIZE | WS_MAXIMIZE | WS_VISIBLE | WS_DISABLED)) | keep;
                    LogEnforced("style");
                } else if (wParam == GWL_EXSTYLE && (ss->styleNew & WS_EX_TOPMOST)) {
                    ss->styleNew &= ~WS_EX_TOPMOST;
                    LogEnforced("always-on-top");
                }
            }
            break;
        case WM_WINDOWPOSCHANGING:
            if (g_haveWantedPlacement && !g_inWindowApply && !g_userMoving && !IsIconic(hWnd)) {
                auto wp = (WINDOWPOS*)lParam;
                if (wp->x == -32000 && wp->y == -32000) break; // being minimized
                int wantW = g_wantRect.right - g_wantRect.left;
                int wantH = g_wantRect.bottom - g_wantRect.top;
                if (!(wp->flags & SWP_NOSIZE) && (wp->cx != wantW || wp->cy != wantH)) {
                    wp->cx = wantW;
                    wp->cy = wantH;
                    LogEnforced("size");
                }
                if (!(wp->flags & SWP_NOMOVE) && (wp->x != g_wantRect.left || wp->y != g_wantRect.top)) {
                    wp->x = g_wantRect.left;
                    wp->y = g_wantRect.top;
                    LogEnforced("position");
                }
                if (!(wp->flags & SWP_NOZORDER) && wp->hwndInsertAfter == HWND_TOPMOST) {
                    wp->hwndInsertAfter = HWND_NOTOPMOST;
                    LogEnforced("always-on-top");
                }
            }
            break;
        case WM_ENTERSIZEMOVE:
            g_userMoving = true;
            break;
        case WM_EXITSIZEMOVE: {
            g_userMoving = false;
            RECT r;
            if (g_haveWantedPlacement && GetWindowRect(hWnd, &r)) {
                g_wantRect = r; // keep the window where the user dropped it
            }
            break;
        }
        case WM_SIZE:
            // Don't let the game react to the resize we make while its device is being set up
            if (g_inWindowApply) {
                return DefWindowProc(hWnd, uMsg, wParam, lParam);
            }
            break;
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_INACTIVE) {
                return DefWindowProc(hWnd, uMsg, wParam, lParam);
            }
            break;
        case WM_ACTIVATEAPP:
            if (wParam == FALSE) {
                return DefWindowProc(hWnd, uMsg, wParam, lParam);
            }
            break;
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
            return DefWindowProc(hWnd, uMsg, wParam, lParam);
    }
    return CallWindowProc(g_oriWndProc, hWnd, uMsg, wParam, lParam);
}

// Install NewWndProc exactly once, whichever thread finds the window first
void InstallSubclass(HWND hWnd) {
    if (!hWnd) return;
    if (InterlockedCompareExchange(&g_subclassed, 1, 0) != 0) return;
    g_gameWnd = hWnd;
    g_oriWndProc = (WNDPROC)SetWindowLongPtr(hWnd, GWLP_WNDPROC, (LONG_PTR)NewWndProc);
    Log("Window procedure hooked (hwnd=%p)", (void*)hWnd);
}

// ---------------------------------------------------------------------------
// Direct3D 9 hooks: force the device into windowed mode
// ---------------------------------------------------------------------------
typedef IDirect3D9* (WINAPI* Direct3DCreate9_t)(UINT);
typedef HRESULT (STDMETHODCALLTYPE* CreateDevice_t)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD,
                                                    D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);
typedef HRESULT (STDMETHODCALLTYPE* Reset_t)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
typedef HRESULT (STDMETHODCALLTYPE* Present_t)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);

Direct3DCreate9_t g_origDirect3DCreate9 = NULL;
CreateDevice_t g_origCreateDevice = NULL;
Reset_t g_origReset = NULL;
Present_t g_origPresent = NULL;
IDirect3DDevice9* volatile g_gameDevice = NULL; // the game's device, which we turned windowed

const int VTBL_D3D9_CREATEDEVICE = 16;  // IDirect3D9::CreateDevice
const int VTBL_DEVICE_RESET = 16;       // IDirect3DDevice9::Reset
const int VTBL_DEVICE_PRESENT = 17;     // IDirect3DDevice9::Present

bool UseLetterbox() {
    return g_windowMode == WINDOWMODE_BORDERLESS && g_keepAspect && !g_letterboxFailed;
}

void PatchPointer(void** slot, void* value) {
    DWORD oldProtect;
    if (VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProtect)) {
        *slot = value;
        VirtualProtect(slot, sizeof(void*), oldProtect, &oldProtect);
    }
}

void MakeWindowed(D3DPRESENT_PARAMETERS* pp, HWND hFocusWindow) {
    if (!pp) return;
    Log("Game requested %ux%u, windowed=%d, refresh=%u, interval=0x%X",
        pp->BackBufferWidth, pp->BackBufferHeight, pp->Windowed,
        pp->FullScreen_RefreshRateInHz, pp->PresentationInterval);

    pp->Windowed = TRUE;
    pp->FullScreen_RefreshRateInHz = 0; // must be 0 for a windowed device
    if (pp->PresentationInterval != D3DPRESENT_INTERVAL_IMMEDIATE &&
        pp->PresentationInterval != D3DPRESENT_INTERVAL_DEFAULT &&
        pp->PresentationInterval != D3DPRESENT_INTERVAL_ONE) {
        pp->PresentationInterval = D3DPRESENT_INTERVAL_ONE;
    }

    // Drawing into part of the window (for black bars) is officially supported only
    // with the COPY swap effect, which can't be combined with in-game anti-aliasing
    if (UseLetterbox() && pp->MultiSampleType == D3DMULTISAMPLE_NONE) {
        pp->SwapEffect = D3DSWAPEFFECT_COPY;
        pp->BackBufferCount = 1;
    }
    g_backBufferWidth = pp->BackBufferWidth;
    g_backBufferHeight = pp->BackBufferHeight;

    HWND hWnd = pp->hDeviceWindow ? pp->hDeviceWindow : hFocusWindow;
    InstallSubclass(hWnd);
    ApplyWindowMode(hWnd, pp->BackBufferWidth, pp->BackBufferHeight);
}

// Direct3D gets a windowed copy of the game's settings. The game's own struct is
// left saying "fullscreen" so it keeps asking for its real resolution: if it saw
// Windowed=TRUE it would size its buffers to the whole window, title bar included,
// and leave black bars at the bottom and right.
void CopyResultBack(D3DPRESENT_PARAMETERS* gamePP, const D3DPRESENT_PARAMETERS& used) {
    BOOL windowed = gamePP->Windowed;
    UINT refresh = gamePP->FullScreen_RefreshRateInHz;
    UINT interval = gamePP->PresentationInterval;
    D3DSWAPEFFECT swapEffect = gamePP->SwapEffect;
    UINT backBufferCount = gamePP->BackBufferCount;
    *gamePP = used; // keep anything else Direct3D filled in (formats)
    gamePP->Windowed = windowed;
    gamePP->FullScreen_RefreshRateInHz = refresh;
    gamePP->PresentationInterval = interval;
    gamePP->SwapEffect = swapEffect;
    if (backBufferCount != 0) gamePP->BackBufferCount = backBufferCount;
}

// Borderless with KeepAspectRatio: draw the frame centred at its own shape and
// paint the unused strips black, instead of stretching it over the whole monitor
HRESULT STDMETHODCALLTYPE HookedPresent(IDirect3DDevice9* self, const RECT* src, const RECT* dst,
                                        HWND overrideWnd, const RGNDATA* dirty) {
    HWND hWnd = g_gameWnd;
    if (!UseLetterbox() || self != g_gameDevice || dst || overrideWnd || !hWnd ||
        g_backBufferWidth == 0 || g_backBufferHeight == 0) {
        return g_origPresent(self, src, dst, overrideWnd, dirty);
    }

    RECT client;
    if (!GetClientRect(hWnd, &client) || client.right <= 0 || client.bottom <= 0) {
        return g_origPresent(self, src, dst, overrideWnd, dirty);
    }

    // Largest rectangle with the game's shape that fits the window, centred
    LONG cw = client.right, ch = client.bottom;
    LONG w = cw, h = (LONG)((double)cw * g_backBufferHeight / g_backBufferWidth + 0.5);
    if (h > ch) {
        h = ch;
        w = (LONG)((double)ch * g_backBufferWidth / g_backBufferHeight + 0.5);
    }
    RECT target = { (cw - w) / 2, (ch - h) / 2, 0, 0 };
    target.right = target.left + w;
    target.bottom = target.top + h;

    if (w == cw && h == ch) {
        return g_origPresent(self, src, dst, overrideWnd, dirty);
    }

    // Black bars (left/right or top/bottom)
    HDC dc = GetDC(hWnd);
    if (dc) {
        HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
        RECT bars[4] = {
            { 0, 0, target.left, ch },              // left
            { target.right, 0, cw, ch },            // right
            { target.left, 0, target.right, target.top },   // top
            { target.left, target.bottom, target.right, ch } // bottom
        };
        for (const RECT& bar : bars) {
            if (bar.right > bar.left && bar.bottom > bar.top) FillRect(dc, &bar, black);
        }
        ReleaseDC(hWnd, dc);
    }

    HRESULT hr = g_origPresent(self, src, &target, overrideWnd, dirty);
    if (hr == D3DERR_INVALIDCALL) {
        // This driver/setup won't draw into part of the window: fall back to stretching
        g_letterboxFailed = true;
        Log("Present refused black bars (0x%08lX); falling back to stretching", (unsigned long)hr);
        hr = g_origPresent(self, src, NULL, overrideWnd, dirty);
    }
    return hr;
}

// ---------------------------------------------------------------------------
// Installing the hooks
//
// Windows' d3d9.dll starts its functions with a 2-byte "mov edi, edi" and leaves
// 5 spare bytes before each one, so they can be hooked in place ("hot-patching").
// Hooking the code itself catches every caller, including other mods (SA-MP,
// overlays) that keep their own pointer to the original function. If a function
// lacks that gap we fall back to replacing its entry in the object's vtable.
// ---------------------------------------------------------------------------
enum HookState { HOOK_NONE, HOOK_HOTPATCH, HOOK_VTABLE };

bool HotPatch(BYTE* func, void* hook, void** orig) {
    BYTE* gap = func - 5;
    DWORD oldProtect;

    if (func[0] == 0x8B && func[1] == 0xFF) { // mov edi, edi
        for (int i = 0; i < 5; i++) {
            if (gap[i] != 0xCC && gap[i] != 0x90) return false;
        }
        if (!VirtualProtect(gap, 7, PAGE_EXECUTE_READWRITE, &oldProtect)) return false;
        *orig = func + 2;                                   // the real code, past the 2-byte jump
        gap[0] = 0xE9;                                      // jmp hook
        *(DWORD*)(gap + 1) = (DWORD)((BYTE*)hook - func);   // relative to the end of the jmp
        *(volatile WORD*)func = 0xF9EB;                     // jmp short back to the gap
        VirtualProtect(gap, 7, oldProtect, &oldProtect);
        FlushInstructionCache(GetCurrentProcess(), gap, 7);
        return true;
    }

    if (func[0] == 0xEB && func[1] == 0xF9 && gap[0] == 0xE9) {
        // Another mod already hooked it this way: call its hook as our "original"
        BYTE* theirs = func + *(INT32*)(gap + 1);
        if (theirs == (BYTE*)hook) return true;
        if (!VirtualProtect(gap, 5, PAGE_EXECUTE_READWRITE, &oldProtect)) return false;
        *orig = theirs;
        *(DWORD*)(gap + 1) = (DWORD)((BYTE*)hook - func);
        VirtualProtect(gap, 5, oldProtect, &oldProtect);
        FlushInstructionCache(GetCurrentProcess(), gap, 5);
        Log("  (chained after another mod's hook at %p)", (void*)theirs);
        return true;
    }
    return false;
}

void HookMethod(void* object, int index, void* hook, void** orig, HookState* state, const char* name) {
    void** vtbl = *(void***)object;
    void* target = vtbl[index];
    if (target == hook || *state == HOOK_HOTPATCH) return;

    if (*state == HOOK_NONE && HotPatch((BYTE*)target, hook, orig)) {
        *state = HOOK_HOTPATCH;
        Log("Hooked %s in d3d9 code at %p", name, target);
        return;
    }
    // vtable fallback (also covers a new object whose vtable we haven't patched yet)
    if (*state == HOOK_NONE) *orig = target;
    else if (target != *orig) return; // some other function there; leave it alone
    *state = HOOK_VTABLE;
    PatchPointer(&vtbl[index], hook);
    Log("Hooked %s via its vtable", name);
}

HookState g_createDeviceHook = HOOK_NONE, g_resetHook = HOOK_NONE, g_presentHook = HOOK_NONE;

HRESULT STDMETHODCALLTYPE HookedReset(IDirect3DDevice9* self, D3DPRESENT_PARAMETERS* gamePP) {
    // Only the game's device, and only when it asks for fullscreen
    if (!gamePP || gamePP->Windowed || self != g_gameDevice) {
        return g_origReset(self, gamePP);
    }
    Log("IDirect3DDevice9::Reset");
    D3DPRESENT_PARAMETERS pp = *gamePP;
    MakeWindowed(&pp, g_gameWnd);
    HRESULT hr = g_origReset(self, &pp);
    CopyResultBack(gamePP, pp);
    Log("Reset returned 0x%08lX", (unsigned long)hr);
    return hr;
}

HRESULT STDMETHODCALLTYPE HookedCreateDevice(IDirect3D9* self, UINT adapter, D3DDEVTYPE type,
                                             HWND hFocusWindow, DWORD flags,
                                             D3DPRESENT_PARAMETERS* gamePP, IDirect3DDevice9** ppDevice) {
    // Devices that already ask for a window (e.g. other mods' hidden probe devices) are left alone
    if (!gamePP || gamePP->Windowed) {
        return g_origCreateDevice(self, adapter, type, hFocusWindow, flags, gamePP, ppDevice);
    }
    Log("IDirect3D9::CreateDevice");
    D3DPRESENT_PARAMETERS pp = *gamePP;
    MakeWindowed(&pp, hFocusWindow);
    HRESULT hr = g_origCreateDevice(self, adapter, type, hFocusWindow, flags, &pp, ppDevice);
    CopyResultBack(gamePP, pp);
    Log("CreateDevice returned 0x%08lX", (unsigned long)hr);

    if (SUCCEEDED(hr) && ppDevice && *ppDevice) {
        g_gameDevice = *ppDevice;
        HookMethod(*ppDevice, VTBL_DEVICE_RESET, (void*)HookedReset, (void**)&g_origReset,
                   &g_resetHook, "IDirect3DDevice9::Reset");
        HookMethod(*ppDevice, VTBL_DEVICE_PRESENT, (void*)HookedPresent, (void**)&g_origPresent,
                   &g_presentHook, "IDirect3DDevice9::Present");
    }
    return hr;
}

IDirect3D9* WINAPI HookedDirect3DCreate9(UINT sdkVersion) {
    IDirect3D9* d3d = g_origDirect3DCreate9(sdkVersion);
    Log("Direct3DCreate9 returned %p", (void*)d3d);
    if (d3d) {
        HookMethod(d3d, VTBL_D3D9_CREATEDEVICE, (void*)HookedCreateDevice, (void**)&g_origCreateDevice,
                   &g_createDeviceHook, "IDirect3D9::CreateDevice");
    }
    return d3d;
}

// Replace an imported function in the game executable's import table
bool HookImport(HMODULE module, const char* dllName, const char* funcName, void* newFunc, void** origFunc) {
    BYTE* base = (BYTE*)module;
    auto dos = (PIMAGE_DOS_HEADER)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto nt = (PIMAGE_NT_HEADERS)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;

    // Fallback match by address, for imports whose names were stripped
    void* realFunc = NULL;
    HMODULE dll = GetModuleHandleA(dllName);
    if (dll) realFunc = (void*)GetProcAddress(dll, funcName);

    for (auto desc = (PIMAGE_IMPORT_DESCRIPTOR)(base + dir.VirtualAddress); desc->Name; desc++) {
        if (_stricmp((const char*)(base + desc->Name), dllName) != 0) continue;

        auto thunk = (PIMAGE_THUNK_DATA)(base + desc->FirstThunk);
        auto nameThunk = desc->OriginalFirstThunk ? (PIMAGE_THUNK_DATA)(base + desc->OriginalFirstThunk) : NULL;

        for (; thunk->u1.Function; thunk++, nameThunk = nameThunk ? nameThunk + 1 : NULL) {
            bool match = false;
            if (nameThunk && !IMAGE_SNAP_BY_ORDINAL(nameThunk->u1.Ordinal)) {
                auto byName = (PIMAGE_IMPORT_BY_NAME)(base + nameThunk->u1.AddressOfData);
                match = strcmp((const char*)byName->Name, funcName) == 0;
            }
            if (!match && realFunc && (void*)thunk->u1.Function == realFunc) match = true;

            if (match) {
                *origFunc = (void*)thunk->u1.Function;
                PatchPointer((void**)&thunk->u1.Function, newFunc);
                return true;
            }
        }
    }
    return false;
}

// Point a DLL's exported function at newFunc, so later GetProcAddress calls return it
bool HookExport(HMODULE module, const char* funcName, void* newFunc) {
    BYTE* base = (BYTE*)module;
    auto dos = (PIMAGE_DOS_HEADER)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto nt = (PIMAGE_NT_HEADERS)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.VirtualAddress) return false;

    auto exports = (PIMAGE_EXPORT_DIRECTORY)(base + dir.VirtualAddress);
    auto names = (DWORD*)(base + exports->AddressOfNames);
    auto ordinals = (WORD*)(base + exports->AddressOfNameOrdinals);
    auto functions = (DWORD*)(base + exports->AddressOfFunctions);

    for (DWORD i = 0; i < exports->NumberOfNames; i++) {
        if (strcmp((const char*)(base + names[i]), funcName) != 0) continue;
        DWORD* slot = &functions[ordinals[i]];
        DWORD newRva = (DWORD)((UINT_PTR)newFunc - (UINT_PTR)base); // wraps correctly on 32-bit
        DWORD oldProtect;
        if (!VirtualProtect(slot, sizeof(DWORD), PAGE_READWRITE, &oldProtect)) return false;
        *slot = newRva;
        VirtualProtect(slot, sizeof(DWORD), oldProtect, &oldProtect);
        return true;
    }
    return false;
}

// Replace every stored copy of oldPtr inside the game executable's memory.
// Catches import tables filled in by the game's own loader (e.g. the HOODLUM exe).
int ReplacePointerInImage(HMODULE module, void* oldPtr, void* newPtr) {
    BYTE* base = (BYTE*)module;
    auto nt = (PIMAGE_NT_HEADERS)(base + ((PIMAGE_DOS_HEADER)base)->e_lfanew);
    BYTE* end = base + nt->OptionalHeader.SizeOfImage;
    int count = 0;

    BYTE* p = base;
    while (p < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(p, &mbi, sizeof(mbi))) break;
        BYTE* regionEnd = (BYTE*)mbi.BaseAddress + mbi.RegionSize;
        if (regionEnd > end) regionEnd = end;

        const DWORD readable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                               PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
        if (mbi.State == MEM_COMMIT && (mbi.Protect & readable) && !(mbi.Protect & PAGE_GUARD)) {
            for (void** slot = (void**)mbi.BaseAddress; (BYTE*)(slot + 1) <= regionEnd; slot++) {
                if (*slot == oldPtr) {
                    PatchPointer(slot, newPtr);
                    Log("Replaced Direct3DCreate9 pointer at %p", (void*)slot);
                    count++;
                }
            }
        }
        p = regionEnd;
    }
    return count;
}

void InstallWindowedHooks() {
    if (g_windowMode == WINDOWMODE_OFF) return;

    // Load the same d3d9.dll the game will use (a d3d9 wrapper in the game folder wins, as for the game)
    HMODULE d3d9 = LoadLibraryA("d3d9.dll");
    if (!d3d9) {
        Log("ERROR: could not load d3d9.dll; windowed mode is disabled");
        return;
    }
    g_origDirect3DCreate9 = (Direct3DCreate9_t)GetProcAddress(d3d9, "Direct3DCreate9");
    if (!g_origDirect3DCreate9) {
        Log("ERROR: d3d9.dll has no Direct3DCreate9; windowed mode is disabled");
        return;
    }

    HMODULE game = GetModuleHandleA(NULL);
    void* unused = NULL;
    bool any = false;

    // 1. A normal import table entry
    if (HookImport(game, "d3d9.dll", "Direct3DCreate9", (void*)HookedDirect3DCreate9, &unused)) {
        Log("Hooked Direct3DCreate9 in the import table");
        any = true;
    }

    // 2. Pointers the game or its loader already resolved
    if (ReplacePointerInImage(game, (void*)g_origDirect3DCreate9, (void*)HookedDirect3DCreate9) > 0) {
        any = true;
    }

    // 3. Anything that looks it up later with GetProcAddress
    if (HookExport(d3d9, "Direct3DCreate9", (void*)HookedDirect3DCreate9)) {
        Log("Hooked Direct3DCreate9 in d3d9.dll's export table");
        any = true;
    }

    if (!any) {
        Log("ERROR: could not hook Direct3DCreate9; windowed mode is disabled");
    }
}

// Memory patching utilities
void PatchByte(void* address, unsigned char value) {
    DWORD oldProtect;
    VirtualProtect(address, 1, PAGE_EXECUTE_READWRITE, &oldProtect);
    *(unsigned char*)address = value;
    VirtualProtect(address, 1, oldProtect, &oldProtect);
}

void Nop(void* address, int size) {
    DWORD oldProtect;
    VirtualProtect(address, size, PAGE_EXECUTE_READWRITE, &oldProtect);
    memset(address, 0x90, size);
    VirtualProtect(address, size, oldProtect, &oldProtect);
}

void ApplyNeverPausePatches() {
    // Keep game window running when focus is lost (Anti-AFK/No-Pause)
    PatchByte((void*)0x747FB6, 1);
    PatchByte((void*)0x74805A, 1);
    
    // Disable game pausing when focus is lost
    Nop((void*)0x74542B, 8);
    
    // Disable game minimization/pausing when minimized
    Nop((void*)0x53EA88, 6);
}

// Window finding and cursor clipping
struct EnumData {
    DWORD dwProcessId;
    HWND hWnd;
};

BOOL CALLBACK EnumWindowsProc(HWND hWnd, LPARAM lParam) {
    auto dataPtr = (EnumData*)lParam;
    DWORD dwProcessId = 0;
    GetWindowThreadProcessId(hWnd, &dwProcessId);
    
    if (dataPtr->dwProcessId == dwProcessId && IsWindowVisible(hWnd)) {
        char className[256];
        GetClassNameA(hWnd, className, sizeof(className));
        
        if (strcmp(className, "Grand theft auto San Andreas") == 0 || 
            strcmp(className, "GTA: San Andreas") == 0 || 
            strstr(className, "San Andreas") != nullptr) {
            dataPtr->hWnd = hWnd;
            return FALSE; // Stop enumeration
        }
    }
    return TRUE;
}

struct RsGlobalType {
    const char* appName;
    int maximumWidth;
    int maximumHeight;
    int maxFPS;
    int quit;
    void* ps; // psGlobalType*
};

struct psGlobalType {
    HWND window;
    HINSTANCE instance;
    int fullScreen;
};

bool IsGameFullscreen() {
    RsGlobalType* rsGlobal = (RsGlobalType*)0xC17040;
    if (rsGlobal && rsGlobal->ps) {
        psGlobalType* ps = (psGlobalType*)rsGlobal->ps;
        return ps->fullScreen != 0;
    }
    return false;
}

DWORD WINAPI BackgroundThread(LPVOID lpParam) {
    DWORD pid = GetCurrentProcessId();
    
    // Find the main window of our process
    // (the Direct3D hook may find it first and set g_gameWnd itself)
    while (!g_gameWnd) {
        EnumData data = { pid, NULL };
        EnumWindows(EnumWindowsProc, (LPARAM)&data);

        if (data.hWnd) {
            InstallSubclass(data.hWnd);
        } else {
            Sleep(100);
        }
    }
    
    bool isClipped = false;
    bool isTopmostStripped = false;
    bool isMinimizedOnFocusLoss = false;
    while (true) {
        HWND activeWnd = GetForegroundWindow();
        if (activeWnd == g_gameWnd && !IsIconic(g_gameWnd)) {
            // Only clip cursor if cursor is hidden (not in a menu/dialog)
            CURSORINFO ci = { sizeof(CURSORINFO) };
            bool isCursorVisible = false;
            if (GetCursorInfo(&ci)) {
                if (ci.flags & CURSOR_SHOWING) {
                    isCursorVisible = true;
                }
            }
            
            if (g_userMoving) {
                // The user is dragging the window: a clip would pull the cursor (and the
                // window with it) down into the game area
                if (isClipped) {
                    ClipCursor(NULL);
                    isClipped = false;
                }
            } else if (!isCursorVisible) {
                RECT rect;
                if (GetClientRect(g_gameWnd, &rect)) {
                    POINT topLeft = { rect.left, rect.top };
                    POINT bottomRight = { rect.right, rect.bottom };
                    
                    ClientToScreen(g_gameWnd, &topLeft);
                    ClientToScreen(g_gameWnd, &bottomRight);
                    
                    RECT clipRect = { topLeft.x, topLeft.y, bottomRight.x, bottomRight.y };
                    
                    // Exclude primary taskbar area
                    HWND taskbarWnd = FindWindowA("Shell_TrayWnd", NULL);
                    if (taskbarWnd && IsWindowVisible(taskbarWnd)) {
                        RECT tbRect;
                        if (GetWindowRect(taskbarWnd, &tbRect)) {
                            RECT intersection;
                            if (IntersectRect(&intersection, &clipRect, &tbRect)) {
                                if (tbRect.top > clipRect.top && tbRect.bottom >= clipRect.bottom) {
                                    clipRect.bottom = tbRect.top;
                                } else if (tbRect.top <= clipRect.top && tbRect.bottom < clipRect.bottom) {
                                    clipRect.top = tbRect.bottom;
                                } else if (tbRect.left <= clipRect.left && tbRect.right < clipRect.right) {
                                    clipRect.left = tbRect.right;
                                } else if (tbRect.left > clipRect.left && tbRect.right >= clipRect.right) {
                                    clipRect.right = tbRect.left;
                                }
                            }
                        }
                    }
                    
                    // Exclude secondary taskbar area
                    HWND secTaskbarWnd = FindWindowA("Shell_SecondaryTrayWnd", NULL);
                    if (secTaskbarWnd && IsWindowVisible(secTaskbarWnd)) {
                        RECT tbRect;
                        if (GetWindowRect(secTaskbarWnd, &tbRect)) {
                            RECT intersection;
                            if (IntersectRect(&intersection, &clipRect, &tbRect)) {
                                if (tbRect.top > clipRect.top && tbRect.bottom >= clipRect.bottom) {
                                    clipRect.bottom = tbRect.top;
                                } else if (tbRect.top <= clipRect.top && tbRect.bottom < clipRect.bottom) {
                                    clipRect.top = tbRect.bottom;
                                } else if (tbRect.left <= clipRect.left && tbRect.right < clipRect.right) {
                                    clipRect.left = tbRect.right;
                                } else if (tbRect.left > clipRect.left && tbRect.right >= clipRect.right) {
                                    clipRect.right = tbRect.left;
                                }
                            }
                        }
                    }
                    
                    // Start clipping only once the cursor is inside the game area, so a
                    // click on the title bar (to focus or drag the window) isn't yanked
                    // into the game. Once clipped, keep following the window.
                    POINT cursor;
                    bool cursorInside = GetCursorPos(&cursor) && PtInRect(&clipRect, cursor);
                    if ((isClipped || cursorInside) &&
                        clipRect.right > clipRect.left && clipRect.bottom > clipRect.top) {
                        ClipCursor(&clipRect);
                        isClipped = true;
                    }
                }
            } else {
                if (isClipped) {
                    ClipCursor(NULL);
                    isClipped = false;
                }
            }
            isTopmostStripped = false;
            isMinimizedOnFocusLoss = false;
        } else {
            if (isClipped) {
                ClipCursor(NULL);
                isClipped = false;
            }
            if (g_gameWnd && !isMinimizedOnFocusLoss && !IsIconic(g_gameWnd)) {
                // Only minimize real fullscreen; a forced window should stay visible
                if (g_windowMode == WINDOWMODE_OFF && IsGameFullscreen()) {
                    ShowWindow(g_gameWnd, SW_MINIMIZE);
                }
                isMinimizedOnFocusLoss = true;
            }
            if (g_gameWnd && !isTopmostStripped && !IsIconic(g_gameWnd)) {
                LONG_PTR exStyle = GetWindowLongPtr(g_gameWnd, GWL_EXSTYLE);
                if (exStyle & WS_EX_TOPMOST) {
                    SetWindowLongPtr(g_gameWnd, GWL_EXSTYLE, exStyle & ~WS_EX_TOPMOST);
                }
                SetWindowPos(g_gameWnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                isTopmostStripped = true;
            }
        }
        Sleep(20);
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved) {
    switch (ul_reason_for_call) {
        case DLL_PROCESS_ATTACH:
            DisableThreadLibraryCalls(hModule);
            LoadSettings(hModule);
            ApplyNeverPausePatches();
            InstallWindowedHooks();
            CreateThread(NULL, 0, BackgroundThread, NULL, 0, NULL);
            break;
        case DLL_THREAD_ATTACH:
        case DLL_THREAD_DETACH:
        case DLL_PROCESS_DETACH:
            if (ul_reason_for_call == DLL_PROCESS_DETACH) {
                ClipCursor(NULL);
                if (g_gameWnd && g_oriWndProc) {
                    SetWindowLongPtr(g_gameWnd, GWLP_WNDPROC, (LONG_PTR)g_oriWndProc);
                }
            }
            break;
    }
    return TRUE;
}
