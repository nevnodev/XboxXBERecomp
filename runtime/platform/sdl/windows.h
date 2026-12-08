#pragma once
// macOS and Linux with a window (the SDL host, platform/sdl/host.cpp): the Win32 names the shared runtime and game
// files use, on SDL. Settings files keep Windows virtual key codes, so the same settings.toml works on every system;
// GetAsyncKeyState reads them through SDL's scancodes (win32.cpp). A superset of harness/compat/windows.h.
#include <cstdint>
#include <cwchar>

typedef long HRESULT;
typedef void* HANDLE;
typedef void* HMODULE;
typedef void* HWND;
typedef void* HCURSOR;
typedef void* HMONITOR;
typedef void* HDC;
typedef const wchar_t* PCWSTR;
typedef unsigned int UINT;
typedef int BOOL;
typedef uint32_t DWORD;
typedef intptr_t LPARAM;
typedef uintptr_t WPARAM;
#define WINAPI
#define CALLBACK
#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#ifndef MAX_PATH
#define MAX_PATH 260
#endif

struct RECT {
    long left, top, right, bottom;
};
typedef RECT* LPRECT;
struct POINT {
    long x, y;
};

inline HMODULE GetModuleHandleW(const wchar_t*) { return nullptr; }
inline void* GetProcAddress(HMODULE, const char*) { return nullptr; }
inline HANDLE GetCurrentThread() { return nullptr; }

// window messages a game's GameInfo::message names; the SDL host sends WM_KEYDOWN (wp the virtual key), WM_ACTIVATE
enum : uint32_t {
    WM_ACTIVATE = 0x0006, WM_SETCURSOR = 0x0020, WM_INPUT = 0x00FF, WM_KEYDOWN = 0x0100, WM_KEYUP = 0x0101, WM_CHAR = 0x0102,
    WM_SYSKEYDOWN = 0x0104, WM_LBUTTONUP = 0x0202,
};
enum { WA_INACTIVE = 0, WA_ACTIVE = 1, HTCLIENT = 1 };
#define LOWORD(v) ((uint16_t)((uintptr_t)(v) & 0xFFFF))
#define MAKEINTRESOURCEW(i) ((const wchar_t*)(uintptr_t)(uint16_t)(i))
inline HCURSOR LoadCursorW(void*, const wchar_t*) { return nullptr; }
inline HCURSOR SetCursor(HCURSOR) { return nullptr; }

// Windows virtual keys
enum : uint16_t {
    VK_LBUTTON = 0x01, VK_RBUTTON = 0x02, VK_MBUTTON = 0x04, VK_XBUTTON1 = 0x05, VK_XBUTTON2 = 0x06,
    VK_BACK = 0x08, VK_TAB = 0x09, VK_RETURN = 0x0D, VK_SHIFT = 0x10, VK_CONTROL = 0x11, VK_MENU = 0x12,
    VK_PAUSE = 0x13, VK_CAPITAL = 0x14, VK_ESCAPE = 0x1B, VK_SPACE = 0x20, VK_PRIOR = 0x21, VK_NEXT = 0x22,
    VK_END = 0x23, VK_HOME = 0x24, VK_LEFT = 0x25, VK_UP = 0x26, VK_RIGHT = 0x27, VK_DOWN = 0x28, VK_INSERT = 0x2D,
    VK_DELETE = 0x2E, VK_NUMPAD0 = 0x60, VK_NUMPAD1, VK_NUMPAD2, VK_NUMPAD3, VK_NUMPAD4, VK_NUMPAD5, VK_NUMPAD6,
    VK_NUMPAD7, VK_NUMPAD8, VK_NUMPAD9, VK_MULTIPLY = 0x6A, VK_ADD = 0x6B, VK_SUBTRACT = 0x6D, VK_DECIMAL = 0x6E,
    VK_DIVIDE = 0x6F, VK_F1 = 0x70, VK_F2, VK_F3, VK_F4, VK_F5, VK_F6, VK_F7, VK_F8, VK_F9, VK_F10, VK_F11, VK_F12,
    VK_LSHIFT = 0xA0, VK_RSHIFT = 0xA1, VK_LCONTROL = 0xA2, VK_RCONTROL = 0xA3, VK_LMENU = 0xA4, VK_RMENU = 0xA5,
    VK_OEM_1 = 0xBA, VK_OEM_PLUS = 0xBB, VK_OEM_COMMA = 0xBC, VK_OEM_MINUS = 0xBD, VK_OEM_PERIOD = 0xBE,
    VK_OEM_2 = 0xBF, VK_OEM_3 = 0xC0, VK_OEM_4 = 0xDB, VK_OEM_5 = 0xDC, VK_OEM_6 = 0xDD, VK_OEM_7 = 0xDE,
};
short GetAsyncKeyState(int vk);  // bit 15: held now, read from SDL's keyboard and mouse state
HWND GetForegroundWindow();      // the game window while it has the keyboard focus, else none

// displays: SDL's, in SDL's order; a monitor handle is the SDL display id
enum : uint32_t { MONITOR_DEFAULTTOPRIMARY = 1, MONITORINFOF_PRIMARY = 1 };
enum : uint32_t { ENUM_CURRENT_SETTINGS = 0xFFFFFFFFu, ENUM_REGISTRY_SETTINGS = 0xFFFFFFFEu };
enum { SM_CXSCREEN = 0, SM_CYSCREEN = 1 };
enum : uint32_t { DM_PELSWIDTH = 0x80000, DM_PELSHEIGHT = 0x100000 };
struct MONITORINFOEXW {
    DWORD cbSize;
    RECT rcMonitor, rcWork;
    DWORD dwFlags;
    wchar_t szDevice[32];
};
struct DEVMODEW {
    uint16_t dmSize;
    DWORD dmFields, dmBitsPerPel, dmPelsWidth, dmPelsHeight, dmDisplayFrequency;
};
struct DISPLAY_DEVICEW {
    DWORD cb;
    wchar_t DeviceName[32], DeviceString[128];
};
typedef BOOL (*MONITORENUMPROC)(HMONITOR, HDC, LPRECT, LPARAM);
BOOL EnumDisplayMonitors(HDC, const RECT*, MONITORENUMPROC fn, LPARAM p);
HMONITOR MonitorFromPoint(POINT, DWORD flags);
HMONITOR MonitorFromWindow(HWND, DWORD flags);
BOOL GetMonitorInfoW(HMONITOR m, MONITORINFOEXW* mi);
BOOL EnumDisplayDevicesW(const wchar_t* device, DWORD i, DISPLAY_DEVICEW* dd, DWORD);
BOOL EnumDisplaySettingsW(const wchar_t* device, DWORD mode, DEVMODEW* dm);  // pixels, not points
int GetSystemMetrics(int i);
UINT GetWindowsDirectoryW(wchar_t* dir, UINT size);  // none: the settings window takes ImGui's own font

// message boxes: SDL's
enum : UINT { MB_OK = 0, MB_YESNO = 4, MB_ICONERROR = 0x10, MB_ICONWARNING = 0x30, MB_ICONINFORMATION = 0x40,
              MB_DEFBUTTON2 = 0x100 };
enum { IDOK = 1, IDYES = 6, IDNO = 7 };
int MessageBoxW(HWND, const wchar_t* text, const wchar_t* caption, UINT type);

// the virtual key of an SDL scancode, as WM_KEYDOWN's wParam (shift, ctrl and alt as VK_SHIFT, VK_CONTROL, VK_MENU);
// 0 for a key with none
uint16_t VirtualKeyOf(int scancode);
