// The Win32 names of platform/sdl/windows.h on SDL: keys, displays, message boxes
#include "windows.h"

#include <SDL3/SDL.h>

#include <string>
#include <vector>

#include "app/app.h"

namespace {

// a Windows virtual key as SDL scancodes (both sides for shift, ctrl and alt); 0 none
void Scancodes(int vk, SDL_Scancode& a, SDL_Scancode& b) {
    a = b = SDL_SCANCODE_UNKNOWN;
    if (vk >= 'A' && vk <= 'Z') {
        a = SDL_Scancode(SDL_SCANCODE_A + (vk - 'A'));
        return;
    }
    if (vk >= '1' && vk <= '9') {
        a = SDL_Scancode(SDL_SCANCODE_1 + (vk - '1'));
        return;
    }
    if (vk >= VK_F1 && vk <= VK_F12) {
        a = SDL_Scancode(SDL_SCANCODE_F1 + (vk - VK_F1));
        return;
    }
    if (vk >= VK_NUMPAD1 && vk <= VK_NUMPAD9) {
        a = SDL_Scancode(SDL_SCANCODE_KP_1 + (vk - VK_NUMPAD1));
        return;
    }
    switch (vk) {
        case '0': a = SDL_SCANCODE_0; break;
        case VK_NUMPAD0: a = SDL_SCANCODE_KP_0; break;
        case VK_BACK: a = SDL_SCANCODE_BACKSPACE; break;
        case VK_TAB: a = SDL_SCANCODE_TAB; break;
        case VK_RETURN: a = SDL_SCANCODE_RETURN, b = SDL_SCANCODE_KP_ENTER; break;
        case VK_SHIFT: a = SDL_SCANCODE_LSHIFT, b = SDL_SCANCODE_RSHIFT; break;
        case VK_CONTROL: a = SDL_SCANCODE_LCTRL, b = SDL_SCANCODE_RCTRL; break;
        case VK_MENU: a = SDL_SCANCODE_LALT, b = SDL_SCANCODE_RALT; break;
        case VK_LSHIFT: a = SDL_SCANCODE_LSHIFT; break;
        case VK_RSHIFT: a = SDL_SCANCODE_RSHIFT; break;
        case VK_LCONTROL: a = SDL_SCANCODE_LCTRL; break;
        case VK_RCONTROL: a = SDL_SCANCODE_RCTRL; break;
        case VK_LMENU: a = SDL_SCANCODE_LALT; break;
        case VK_RMENU: a = SDL_SCANCODE_RALT; break;
        case VK_PAUSE: a = SDL_SCANCODE_PAUSE; break;
        case VK_CAPITAL: a = SDL_SCANCODE_CAPSLOCK; break;
        case VK_ESCAPE: a = SDL_SCANCODE_ESCAPE; break;
        case VK_SPACE: a = SDL_SCANCODE_SPACE; break;
        case VK_PRIOR: a = SDL_SCANCODE_PAGEUP; break;
        case VK_NEXT: a = SDL_SCANCODE_PAGEDOWN; break;
        case VK_END: a = SDL_SCANCODE_END; break;
        case VK_HOME: a = SDL_SCANCODE_HOME; break;
        case VK_LEFT: a = SDL_SCANCODE_LEFT; break;
        case VK_UP: a = SDL_SCANCODE_UP; break;
        case VK_RIGHT: a = SDL_SCANCODE_RIGHT; break;
        case VK_DOWN: a = SDL_SCANCODE_DOWN; break;
        case VK_INSERT: a = SDL_SCANCODE_INSERT; break;
        case VK_DELETE: a = SDL_SCANCODE_DELETE; break;
        case VK_MULTIPLY: a = SDL_SCANCODE_KP_MULTIPLY; break;
        case VK_ADD: a = SDL_SCANCODE_KP_PLUS; break;
        case VK_SUBTRACT: a = SDL_SCANCODE_KP_MINUS; break;
        case VK_DECIMAL: a = SDL_SCANCODE_KP_PERIOD; break;
        case VK_DIVIDE: a = SDL_SCANCODE_KP_DIVIDE; break;
        case VK_OEM_1: a = SDL_SCANCODE_SEMICOLON; break;
        case VK_OEM_PLUS: a = SDL_SCANCODE_EQUALS; break;
        case VK_OEM_COMMA: a = SDL_SCANCODE_COMMA; break;
        case VK_OEM_MINUS: a = SDL_SCANCODE_MINUS; break;
        case VK_OEM_PERIOD: a = SDL_SCANCODE_PERIOD; break;
        case VK_OEM_2: a = SDL_SCANCODE_SLASH; break;
        case VK_OEM_3: a = SDL_SCANCODE_GRAVE; break;
        case VK_OEM_4: a = SDL_SCANCODE_LEFTBRACKET; break;
        case VK_OEM_5: a = SDL_SCANCODE_BACKSLASH; break;
        case VK_OEM_6: a = SDL_SCANCODE_RIGHTBRACKET; break;
        case VK_OEM_7: a = SDL_SCANCODE_APOSTROPHE; break;
        default: break;
    }
}

SDL_DisplayID Display(HMONITOR m) { return SDL_DisplayID(reinterpret_cast<uintptr_t>(m)); }
HMONITOR Handle(SDL_DisplayID id) { return reinterpret_cast<HMONITOR>(uintptr_t(id)); }

// "\\.\DISPLAY<id>", as a Windows device name, and back
void DeviceName(SDL_DisplayID id, wchar_t* out, size_t n) { std::swprintf(out, n, L"\\\\.\\DISPLAY%u", unsigned(id)); }
SDL_DisplayID FromDeviceName(const wchar_t* name) {
    const wchar_t* p = name ? std::wcsstr(name, L"DISPLAY") : nullptr;
    return p ? SDL_DisplayID(std::wcstoul(p + 7, nullptr, 10)) : SDL_GetPrimaryDisplay();
}

std::wstring Wide(const char* s) {
    std::wstring w;
    // UTF-8 to UTF-32 (wchar_t is 4 bytes here)
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s ? s : ""); *p;) {
        uint32_t c = *p++;
        int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (more) c &= 0x3F >> more;
        while (more-- && (*p & 0xC0) == 0x80) c = (c << 6) | (*p++ & 0x3F);
        w += wchar_t(c);
    }
    return w;
}

std::string Utf8(const wchar_t* w) {
    std::string s;
    for (; w && *w; w++) {
        uint32_t c = uint32_t(*w);
        if (c < 0x80) s += char(c);
        else if (c < 0x800) s += char(0xC0 | c >> 6), s += char(0x80 | (c & 0x3F));
        else if (c < 0x10000) s += char(0xE0 | c >> 12), s += char(0x80 | ((c >> 6) & 0x3F)), s += char(0x80 | (c & 0x3F));
        else s += char(0xF0 | c >> 18), s += char(0x80 | ((c >> 12) & 0x3F)), s += char(0x80 | ((c >> 6) & 0x3F)),
             s += char(0x80 | (c & 0x3F));
    }
    return s;
}

}  // namespace

short GetAsyncKeyState(int vk) {
    if (vk >= VK_LBUTTON && vk <= VK_XBUTTON2 && vk != 0x03) {
        SDL_MouseButtonFlags b = SDL_GetMouseState(nullptr, nullptr);
        SDL_MouseButtonFlags want = vk == VK_LBUTTON   ? SDL_BUTTON_LMASK
                                    : vk == VK_RBUTTON ? SDL_BUTTON_RMASK
                                    : vk == VK_MBUTTON ? SDL_BUTTON_MMASK
                                    : vk == VK_XBUTTON1 ? SDL_BUTTON_X1MASK
                                                        : SDL_BUTTON_X2MASK;
        return (b & want) ? short(0x8000) : 0;
    }
    SDL_Scancode a, b;
    Scancodes(vk, a, b);
    int n = 0;
    const bool* keys = SDL_GetKeyboardState(&n);
    bool down = (a && a < n && keys[a]) || (b && b < n && keys[b]);
    return down ? short(0x8000) : 0;
}

uint16_t VirtualKeyOf(int scancode) {
    static const auto table = [] {
        std::vector<uint16_t> t(SDL_SCANCODE_COUNT, 0);
        for (int vk = 0xFE; vk >= 0x08; vk--) {  // downwards: the generic shift, ctrl and alt win over the sided ones
            SDL_Scancode a, b;
            Scancodes(vk, a, b);
            if (a) t[a] = uint16_t(vk);
            if (b) t[b] = uint16_t(vk);
        }
        return t;
    }();
    return scancode > 0 && scancode < int(table.size()) ? table[size_t(scancode)] : 0;
}

HWND GetForegroundWindow() {
    auto* w = static_cast<SDL_Window*>(app::Window());
    return w && (SDL_GetWindowFlags(w) & SDL_WINDOW_INPUT_FOCUS) ? w : nullptr;
}

BOOL EnumDisplayMonitors(HDC, const RECT*, MONITORENUMPROC fn, LPARAM p) {
    int count = 0;
    SDL_DisplayID* ids = SDL_GetDisplays(&count);
    for (int i = 0; ids && i < count; i++) {
        RECT r{};
        if (!fn(Handle(ids[i]), nullptr, &r, p)) break;
    }
    SDL_free(ids);
    return TRUE;
}

HMONITOR MonitorFromPoint(POINT, DWORD) { return Handle(SDL_GetPrimaryDisplay()); }
HMONITOR MonitorFromWindow(HWND w, DWORD) {
    SDL_DisplayID id = w ? SDL_GetDisplayForWindow(static_cast<SDL_Window*>(w)) : 0;
    return Handle(id ? id : SDL_GetPrimaryDisplay());
}

BOOL GetMonitorInfoW(HMONITOR m, MONITORINFOEXW* mi) {
    SDL_DisplayID id = Display(m);
    SDL_Rect b, u;
    if (!SDL_GetDisplayBounds(id, &b)) return FALSE;
    if (!SDL_GetDisplayUsableBounds(id, &u)) u = b;
    mi->rcMonitor = {b.x, b.y, b.x + b.w, b.y + b.h};
    mi->rcWork = {u.x, u.y, u.x + u.w, u.y + u.h};
    mi->dwFlags = id == SDL_GetPrimaryDisplay() ? MONITORINFOF_PRIMARY : 0;
    DeviceName(id, mi->szDevice, 32);
    return TRUE;
}

BOOL EnumDisplayDevicesW(const wchar_t* device, DWORD i, DISPLAY_DEVICEW* dd, DWORD) {
    if (i) return FALSE;
    SDL_DisplayID id = FromDeviceName(device);
    const char* name = SDL_GetDisplayName(id);
    if (!name) return FALSE;
    std::wstring w = Wide(name);
    std::swprintf(dd->DeviceString, 128, L"%ls", w.c_str());
    DeviceName(id, dd->DeviceName, 32);
    return TRUE;
}

BOOL EnumDisplaySettingsW(const wchar_t* device, DWORD mode, DEVMODEW* dm) {
    SDL_DisplayID id = FromDeviceName(device);
    const SDL_DisplayMode* m = nullptr;
    SDL_DisplayMode** list = nullptr;
    if (mode == ENUM_CURRENT_SETTINGS) {
        m = SDL_GetCurrentDisplayMode(id);
    } else if (mode == ENUM_REGISTRY_SETTINGS) {
        m = SDL_GetDesktopDisplayMode(id);
    } else {
        int count = 0;
        list = SDL_GetFullscreenDisplayModes(id, &count);
        if (list && int(mode) < count) m = list[mode];
    }
    bool ok = m != nullptr;
    if (ok) {
        // SDL's modes are in points; Windows' and the renderer's sizes are pixels
        float d = m->pixel_density > 0 ? m->pixel_density : 1.0f;
        dm->dmPelsWidth = DWORD(m->w * d + 0.5f);
        dm->dmPelsHeight = DWORD(m->h * d + 0.5f);
        dm->dmBitsPerPel = 32;
        dm->dmDisplayFrequency = DWORD(m->refresh_rate + 0.5f);
        dm->dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    }
    SDL_free(list);
    return ok ? TRUE : FALSE;
}

int GetSystemMetrics(int i) {
    DEVMODEW dm{};
    if (!EnumDisplaySettingsW(nullptr, ENUM_REGISTRY_SETTINGS, &dm)) return i == SM_CXSCREEN ? 1280 : 720;
    return int(i == SM_CXSCREEN ? dm.dmPelsWidth : dm.dmPelsHeight);
}

UINT GetWindowsDirectoryW(wchar_t* dir, UINT size) {
    if (size) dir[0] = 0;
    return 0;
}

int MessageBoxW(HWND w, const wchar_t* text, const wchar_t* caption, UINT type) {
    std::string t = Utf8(text), c = Utf8(caption);
    SDL_MessageBoxButtonData yes_no[] = {
        {(type & MB_DEFBUTTON2) ? 0u : SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, IDYES, "Yes"},
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT | ((type & MB_DEFBUTTON2) ? SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT : 0u), IDNO,
         "No"}};
    SDL_MessageBoxButtonData ok[] = {
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, IDOK, "OK"}};
    bool ask = (type & 0xF) == MB_YESNO;
    SDL_MessageBoxData data{};
    data.flags = (type & 0xF0) == MB_ICONERROR     ? SDL_MESSAGEBOX_ERROR
                 : (type & 0xF0) == MB_ICONWARNING ? SDL_MESSAGEBOX_WARNING
                                                   : SDL_MESSAGEBOX_INFORMATION;
    data.window = static_cast<SDL_Window*>(w);
    data.title = c.c_str();
    data.message = t.c_str();
    data.numbuttons = ask ? 2 : 1;
    data.buttons = ask ? yes_no : ok;
    int pressed = ask ? IDNO : IDOK;
    if (!SDL_ShowMessageBox(&data, &pressed)) return ask ? IDNO : IDOK;
    return pressed;
}
