#include "core/speech.h"

#include <cstdlib>
#include <filesystem>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace speech {

#ifdef _WIN32
namespace {
using SpeakFn = void (*)(const char*);
SpeakFn AddOn() {
    static SpeakFn fn = [] {
        wchar_t path[MAX_PATH];
        DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (!n || n >= MAX_PATH) return SpeakFn(nullptr);
        std::wstring dll = (std::filesystem::path(path).parent_path() / L"version.dll").wstring();
        HMODULE m = GetModuleHandleW(dll.c_str());
        return m ? reinterpret_cast<SpeakFn>(GetProcAddress(m, "fn2access_Speak")) : SpeakFn(nullptr);
    }();
    return fn;
}
}  // namespace
void Say(const std::string& text) {
    if (SpeakFn fn = AddOn(); fn && !text.empty()) fn(text.c_str());
}
bool Active() { return AddOn() != nullptr; }
#elif defined(__APPLE__) && defined(XBE_SDL_HOST)
// platform/sdl/speech_mac.mm
#else
void Say(const std::string&) {}
bool Active() { return false; }
#endif

}  // namespace speech
