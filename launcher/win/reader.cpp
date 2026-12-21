// The launcher read aloud (screen.h's Say and Focused): NVDA speaks, through its controller client, and the item the
// controller or keyboard is on comes from Dear ImGui's test-engine hooks (IMGUI_ENABLE_TEST_ENGINE on this target),
// which every button and check box calls with its label.
#define IMGUI_DEFINE_MATH_OPERATORS
#include <imgui.h>
#include <imgui_internal.h>

#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

#include <windows.h>
#include <tlhelp32.h>

#include "screen.h"

namespace {

launcher::FocusedItem g_seen;  // the nav item, as this frame's widgets report it

// nvdaControllerClient64.dll: beside the launcher, else the copy built into it (resource 2, when the build had one),
// written beside it (or into %TEMP% when that folder is read-only)
struct Nvda {
    unsigned long(__stdcall* test)() = nullptr;
    unsigned long(__stdcall* speak)(const wchar_t*) = nullptr;
    unsigned long(__stdcall* cancel)() = nullptr;
};
HMODULE LoadClient(const std::filesystem::path& dll) {
    return std::filesystem::exists(dll) ? LoadLibraryW(dll.c_str()) : nullptr;
}
bool WriteBuiltIn(const std::filesystem::path& to) {
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(2), MAKEINTRESOURCEW(10));  // RT_RCDATA
    HGLOBAL g = r ? LoadResource(nullptr, r) : nullptr;
    const void* bytes = g ? LockResource(g) : nullptr;
    if (!bytes) return false;
    std::error_code ec;
    std::filesystem::create_directories(to.parent_path(), ec);
    std::ofstream out(to, std::ios::binary);
    out.write(static_cast<const char*>(bytes), SizeofResource(nullptr, r));
    return bool(out);
}
// NVDA running: its process (nvda.exe), looked for before anything is written
bool NvdaProcess() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof e;
    bool found = false;
    for (BOOL more = Process32FirstW(snap, &e); more && !found; more = Process32NextW(snap, &e))
        found = _wcsicmp(e.szExeFile, L"nvda.exe") == 0;
    CloseHandle(snap);
    return found;
}
// the client, once NVDA runs (looked for again at each word until then, so NVDA started later still speaks): for
// everyone else nothing is loaded or written, and the launcher is as it was
std::mutex g_client_lock;
Nvda g_client;
bool g_loaded = false;
const Nvda& Client() {
    std::lock_guard hold(g_client_lock);
    if (g_loaded || !NvdaProcess()) return g_client;
    g_loaded = true;
    g_client = [] {
        Nvda c;
        wchar_t path[MAX_PATH];
        DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (!n || n >= MAX_PATH) return c;
        const std::filesystem::path beside = std::filesystem::path(path).parent_path() / L"nvdaControllerClient64.dll";
        wchar_t temp[MAX_PATH];
        GetTempPathW(MAX_PATH, temp);
        const std::filesystem::path spare = std::filesystem::path(temp) / L"FightNight2Launcher" / L"nvdaControllerClient64.dll";
        HMODULE m = LoadClient(beside);
        if (!m && WriteBuiltIn(beside)) m = LoadClient(beside);
        if (!m && (std::filesystem::exists(spare) || WriteBuiltIn(spare))) m = LoadClient(spare);
        if (!m) return c;
        c.test = reinterpret_cast<decltype(c.test)>(GetProcAddress(m, "nvdaController_testIfRunning"));
        c.speak = reinterpret_cast<decltype(c.speak)>(GetProcAddress(m, "nvdaController_speakText"));
        c.cancel = reinterpret_cast<decltype(c.cancel)>(GetProcAddress(m, "nvdaController_cancelSpeech"));
        if (!c.test || !c.speak || !c.cancel) c = Nvda{};
        return c;
    }();
    return g_client;
}

// NVDA is asked on a thread of its own (its calls go to another process): the newest text wins
std::mutex g_lock;
std::condition_variable g_wake;
std::wstring g_pending;
bool g_has = false;

}  // namespace

// Dear ImGui's test-engine hooks: the label and state of the item navigation is on
void ImGuiTestEngineHook_ItemAdd(ImGuiContext*, ImGuiID, const ImRect&, const ImGuiLastItemData*) {}
void ImGuiTestEngineHook_ItemInfo(ImGuiContext* ctx, ImGuiID id, const char* label, ImGuiItemStatusFlags flags) {
    if (!label || id == 0 || id != ctx->NavId) return;
    g_seen.id = id;
    g_seen.raw = label;
    g_seen.label = std::string(label, ImGui::FindRenderedTextEnd(label));
    g_seen.checkable = (flags & ImGuiItemStatusFlags_Checkable) != 0;
    g_seen.checked = (flags & ImGuiItemStatusFlags_Checked) != 0;
    g_seen.disabled = (ctx->LastItemData.InFlags & ImGuiItemFlags_Disabled) != 0;
}
void ImGuiTestEngineHook_Log(ImGuiContext*, const char*, ...) {}
const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext*, ImGuiID) { return nullptr; }

namespace launcher {

void ReaderStart() {
    if (GImGui) GImGui->TestEngineHookItems = true;
    std::thread([] { Client(); }).detach();  // the client found (or written) before the first word
}

FocusedItem Focused() {
    FocusedItem f = g_seen;
    if (!GImGui || f.id != GImGui->NavId) f = {};
    g_seen = {};
    return f;
}

void Say(const std::string& text) {
    if (text.empty()) return;
    // only while the launcher is the window in front: never over the game or anything else
    DWORD front = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &front);
    if (front != GetCurrentProcessId()) return;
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
                const Nvda& c = Client();
                if (c.test && c.test() == 0) {
                    c.cancel();
                    c.speak(say.c_str());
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

}  // namespace launcher
