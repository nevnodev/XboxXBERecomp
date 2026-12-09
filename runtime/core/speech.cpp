#include "core/speech.h"

#include <cstdlib>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <thread>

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
SpeakFn AddOnSpeak() {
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

// NVDA's controller client beside the exe (as the add-on ships it): testIfRunning 0 while NVDA runs
struct Nvda {
    unsigned long(__stdcall* test)() = nullptr;
    unsigned long(__stdcall* speak)(const wchar_t*) = nullptr;
    unsigned long(__stdcall* cancel)() = nullptr;
};
const Nvda& Client() {
    static const Nvda nvda = [] {
        Nvda c;
        wchar_t path[MAX_PATH];
        DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (!n || n >= MAX_PATH) return c;
        for (const wchar_t* name : {L"nvdaControllerClient64.dll", L"nvdaControllerClient.dll"}) {
            HMODULE m = LoadLibraryW((std::filesystem::path(path).parent_path() / name).c_str());
            if (!m) continue;
            c.test = reinterpret_cast<decltype(c.test)>(GetProcAddress(m, "nvdaController_testIfRunning"));
            c.speak = reinterpret_cast<decltype(c.speak)>(GetProcAddress(m, "nvdaController_speakText"));
            c.cancel = reinterpret_cast<decltype(c.cancel)>(GetProcAddress(m, "nvdaController_cancelSpeech"));
            if (c.test && c.speak && c.cancel) break;
            c = Nvda{};
        }
        return c;
    }();
    return nvda;
}
bool NvdaRunning() { return Client().test && Client().test() == 0; }

// NVDA is asked on a thread of its own (its calls go to another process): the newest text wins
std::mutex g_lock;
std::condition_variable g_wake;
std::wstring g_pending;
bool g_has = false;
void SpeakNvda(const std::string& text) {
    int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (n <= 0) return;
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, w.data(), n);
    static std::once_flag started;
    std::call_once(started, [] {
        std::thread([] {
            for (;;) {
                std::wstring say;
                {
                    std::unique_lock lock(g_lock);
                    g_wake.wait(lock, [] { return g_has; });
                    say = std::move(g_pending);
                    g_has = false;
                }
                if (NvdaRunning()) {
                    Client().cancel();
                    Client().speak(say.c_str());
                }
            }
        }).detach();
    });
    {
        std::lock_guard lock(g_lock);
        g_pending = std::move(w);
        g_has = true;
    }
    g_wake.notify_one();
}
}  // namespace

void Say(const std::string& text) {
    if (text.empty()) return;
    if (SpeakFn fn = AddOnSpeak()) return fn(text.c_str());
    if (Client().speak) SpeakNvda(text);
}
bool Active() { return AddOnSpeak() != nullptr || NvdaRunning(); }
bool AddOn() { return AddOnSpeak() != nullptr; }
#elif defined(__APPLE__) && defined(XBE_SDL_HOST)
// platform/sdl/speech_mac.mm
#else
void Say(const std::string&) {}
bool Active() { return false; }
#endif
#ifndef _WIN32
bool AddOn() { return false; }
#endif

}  // namespace speech
