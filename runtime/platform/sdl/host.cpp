// The host on macOS and Linux: an SDL window and its event loop on the main thread, the settings file, sound
// (platform/sdl/audio.cpp) and controllers (core/input.cpp), in place of app/main.cpp's Win32 window. What app/main.cpp,
// splash.cpp, handover.cpp, system_info.cpp and screenshot.cpp give the runtime on Windows is here.
#include "windows.h"

#include <SDL3/SDL.h>

#include <imgui.h>
#include <backends/imgui_impl_sdl3.h>

#include <sys/sysctl.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "app/app.h"
#include "core/diag.h"
#include "core/input.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "image_symbols.h"
#include "kernel/disc.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

extern char** environ;

namespace app {

namespace {

SDL_Window* g_window = nullptr;
std::atomic<bool> g_active{true};  // the game window has the focus
Uint32 g_apply_event = 0;          // SDL user events: ApplyDisplay and Quit from other threads
Uint32 g_quit_event = 0;
std::string g_game_arg;            // a game folder or disc image from the command line

std::string Narrow(const wchar_t* w) {
    std::string s;
    for (; w && *w; w++) s += char(*w < 0x80 ? *w : '?');
    return s;
}

// window thread only
void ApplyNow() {
    if (!g_window) return;
    const Settings& s = Get();
    if (s.display_mode == DisplayMode::Windowed) {
        SDL_SetWindowFullscreen(g_window, false);
        // the output size is in pixels, a window's in points
        Mode out = Output();
        float scale = SDL_GetDisplayContentScale(SDL_GetDisplayForWindow(g_window));
        if (scale <= 0) scale = 1;
        SDL_SetWindowSize(g_window, int(out.width / scale), int(out.height / scale));
        SDL_SetWindowPosition(g_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    } else {
        // full screen and borderless both take the desktop's own mode: a mode change buys nothing on a Mac
        SDL_SetWindowFullscreenMode(g_window, nullptr);
        SDL_SetWindowFullscreen(g_window, true);
    }
}

void DumpThreads() {
    LOGR("F3: thread stacks");
    gpu::g_capture = true;
    for (auto& t : kernel::Threads())
        if (t->ctx) {
            LOGR("F3: thread %X", t->id);
            kernel::LogGuestStack(*t->ctx, 32);
        }
}

// a key as the Windows host handles it: the host's own keys, then the title's (GameInfo::message)
void Key(const SDL_KeyboardEvent& k) {
    uint16_t vk = VirtualKeyOf(k.scancode);
    bool alt = k.mod & SDL_KMOD_ALT, gui = k.mod & SDL_KMOD_GUI;
    // Alt+Enter as on Windows, and the Mac's own Cmd+Ctrl+F: a window against the full screen
    if (k.down && !k.repeat && ((alt && vk == VK_RETURN) || (gui && (k.mod & SDL_KMOD_CTRL) && k.scancode == SDL_SCANCODE_F))) {
        static DisplayMode full = DisplayMode::Borderless;
        {
            std::lock_guard lock(UiLock());
            Settings& s = Get();
            if (s.display_mode != DisplayMode::Windowed) full = s.display_mode;
            s.display_mode = s.display_mode == DisplayMode::Windowed ? full : DisplayMode::Windowed;
            Save();
        }
        LOGR("full screen toggle: %s", Get().display_mode == DisplayMode::Windowed ? "window" : "full screen");
        ApplyNow();
        return;
    }
    // Cmd+V (and Ctrl+V) as Windows' Ctrl+V: the paste character 0x16, which a title's text entry takes
    if (k.down && !k.repeat && (gui || (k.mod & SDL_KMOD_CTRL)) && k.scancode == SDL_SCANCODE_V && kGame.message) {
        intptr_t result = 0;
        kGame.message(g_window, WM_CHAR, 0x16, 0, &result);
        return;
    }
    if (!vk) return;
    {
        std::lock_guard lock(UiLock());
        // F1 opens and closes the settings window, as on Windows; a key binding it waits for takes the next key
        // and Cmd+, (a Mac's own Settings shortcut): Ctrl+F1 is macOS's, and plain F1 a brightness key unless Fn is held
        const bool settings_key = vk == VK_F1 || ((k.mod & SDL_KMOD_GUI) && k.scancode == SDL_SCANCODE_COMMA);
        if (k.down && !k.repeat && settings_key) {
            ToggleOverlay();
            return;
        }
        if (k.down && OverlayKey(vk)) return;
    }
    uint32_t msg = k.down ? (alt ? WM_SYSKEYDOWN : WM_KEYDOWN) : WM_KEYUP;
    intptr_t lp = (k.repeat ? (1 << 30) : 0) | (alt ? (1 << 29) : 0);
    if (intptr_t result = 0; kGame.message && kGame.message(g_window, msg, vk, lp, &result)) return;
    // the characters Windows' TranslateMessage makes of these keys, which SDL's text input leaves out
    if (k.down && (vk == VK_RETURN || vk == VK_ESCAPE || vk == VK_BACK) && kGame.message) {
        intptr_t result = 0;
        kGame.message(g_window, WM_CHAR, vk == VK_RETURN ? 13 : vk == VK_ESCAPE ? 27 : 8, lp, &result);
    }
    if (!k.down || k.repeat) return;
    switch (vk) {
        case VK_F3: DumpThreads(); break;
        case VK_F4:
            LOGR("F4: frame log requested");
            diag::g_framelog_request = true;
            break;
        case VK_F8:
            if (!diag::g_f8_pressed) LOGR("F8: experiments set to start now begin");
            diag::g_f8_pressed = true;
            break;
        case VK_F12: RequestScreenshot(); break;
        default: break;
    }
}

// typed text as Windows' WM_CHAR, a character a message (a title's on-screen keyboard: GameInfo::message)
void Text(const char* utf8) {
    if (!kGame.message) return;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(utf8); *p; p++) {
        if (*p >= 0x80) continue;  // what the console's keyboards have is ASCII
        intptr_t result = 0;
        kGame.message(g_window, WM_CHAR, *p, 0, &result);
    }
}

// the main thread's loop: SDL's events, until the window closes or the game quits
void Run() {
    // XBE_OPEN_SETTINGS=s (tests): the settings window opens s seconds in, as F1 does
    const char* open_env = std::getenv("XBE_OPEN_SETTINGS");
    auto open_at = std::chrono::steady_clock::now() + std::chrono::seconds(open_env ? std::atoi(open_env) : 0);
    bool open_pending = open_env && *open_env;
    for (;;) {
        if (open_pending && std::chrono::steady_clock::now() >= open_at) {
            open_pending = false;
            std::lock_guard lock(UiLock());
            ToggleOverlay();
        }
        SDL_Event e;
        if (!SDL_WaitEventTimeout(&e, 50)) continue;
        do {
            if (ImGui::GetCurrentContext()) {
                std::lock_guard lock(UiLock());
                ImGui_ImplSDL3_ProcessEvent(&e);
            }
            switch (e.type) {
                case SDL_EVENT_QUIT:
                case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                    LOGR("window: closed");
                    return;
                case SDL_EVENT_KEY_DOWN:
                case SDL_EVENT_KEY_UP: Key(e.key); break;
                case SDL_EVENT_TEXT_INPUT: Text(e.text.text); break;
                case SDL_EVENT_GAMEPAD_ADDED: input::PadAdded(e.gdevice.which); break;
                case SDL_EVENT_GAMEPAD_REMOVED: input::PadRemoved(e.gdevice.which); break;
                case SDL_EVENT_MOUSE_MOTION:
                    if (input::MouseLooking()) input::MouseMoved(int(e.motion.xrel), int(e.motion.yrel));
                    break;
                case SDL_EVENT_MOUSE_WHEEL:
                    if (input::MouseLooking()) input::MouseWheel(int(e.wheel.y * 120));
                    break;
                case SDL_EVENT_WINDOW_FOCUS_GAINED:
                case SDL_EVENT_WINDOW_FOCUS_LOST: {
                    g_active = e.type == SDL_EVENT_WINDOW_FOCUS_GAINED;
                    SDL_SetWindowRelativeMouseMode(g_window, g_active && input::MouseLooking());
                    intptr_t result = 0;
                    if (kGame.message) kGame.message(g_window, WM_ACTIVATE, g_active ? WA_ACTIVE : WA_INACTIVE, 0, &result);
                    break;
                }
                default:
                    if (e.type == g_apply_event) ApplyNow();
                    else if (e.type == g_quit_event) return;
                    break;
            }
        } while (SDL_PollEvent(&e));
        SDL_SetWindowRelativeMouseMode(g_window, g_active && input::MouseLooking());
    }
}

std::string Sysctl(const char* name) {
    char text[256] = {};
    size_t size = sizeof(text) - 1;
    return sysctlbyname(name, text, &size, nullptr, 0) == 0 ? text : "unknown";
}

}  // namespace

std::filesystem::path ExeDir() {
    // beside the executable, as on Windows: settings, logs, the emulated hard disk, and the assets search starts here
    // inside a Mac app bundle, the folder holding the .app: the bundle stays as it was signed, and the game's folder
    // (assets beside the app, or above it) is found as on Windows
    static const std::filesystem::path dir = [] {
        const char* base = SDL_GetBasePath();
        std::filesystem::path p = base ? std::filesystem::path(base) : std::filesystem::current_path();
        std::string s = p.string();
        if (size_t app = s.rfind(".app/Contents/"); app != std::string::npos)
            p = std::filesystem::path(s.substr(0, app + 4)).parent_path();
        return p;
    }();
    return dir;
}

int Instance() {
    static const int n = [] {
        const char* e = std::getenv("INSTANCE");
        return e ? std::max(0, std::min(8, std::atoi(e))) : 0;
    }();
    return n;
}

void* Window() { return g_window; }

std::recursive_mutex& UiLock() {
    static std::recursive_mutex m;
    return m;
}

void ApplyDisplay() {
    SDL_Event e{};
    e.type = g_apply_event;
    SDL_PushEvent(&e);
}

void Quit() {
    LOGR("quit asked for");
    SDL_Event e{};
    e.type = g_quit_event;
    SDL_PushEvent(&e);
}

void OpenGameWindow(bool) {}
bool OpenSplash() { return false; }
void SplashFirstFrame() {}
void CloseSplash() {}
bool StartHandover() { return false; }
bool HandingOver() { return false; }
void FinishHandover() {}

bool Paused() { return Get().pause_unfocused && !g_active && g_window; }

void Pace(uint32_t vblanks) {
    using clock = std::chrono::steady_clock;
    static clock::time_point next = clock::now();
    if (Paused()) {
        LOGR("paused: the window is not in front");
        while (Paused()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        LOGR("resumed");
        next = clock::now();
    }
    uint32_t cap = PaceRate(Get().fps_cap, vblanks);
    auto now = clock::now();
    if (!cap) {
        next = now;
        return;
    }
    auto period = std::chrono::nanoseconds(1000000000ull / cap);
    next += period;
    if (next < now - period) next = now;
    std::this_thread::sleep_until(next - std::chrono::microseconds(500));
    while (clock::now() < next) std::this_thread::yield();
}

void LogSystem() {
    std::time_t now = std::time(nullptr);
    char date[32] = {};
    std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", std::localtime(&now));
    LOGR("%s (%s), %s", Narrow(kGame.title).c_str(), IMAGE_XBE, date);
    LOGR("Path: %s", ExeDir().string().c_str());
    utsname u{};
    uname(&u);
#ifdef __APPLE__
    LOGR("OS: macOS %s (%s %s, %s)", Sysctl("kern.osproductversion").c_str(), u.sysname, u.release, u.machine);
    uint64_t ram = 0;
    size_t size = sizeof(ram);
    sysctlbyname("hw.memsize", &ram, &size, nullptr, 0);
    LOGR("CPU: %s (%d threads)%s", Sysctl("machdep.cpu.brand_string").c_str(), SDL_GetNumLogicalCPUCores(),
         [] {
             int translated = 0;
             size_t n = sizeof(translated);
             return sysctlbyname("sysctl.proc_translated", &translated, &n, nullptr, 0) == 0 && translated
                        ? ", this x86_64 build under Rosetta"
                        : "";
         }());
    LOGR("RAM: %.1f GB", double(ram) / 1073741824.0);
#else
    LOGR("OS: %s %s (%s)", u.sysname, u.release, u.machine);
    LOGR("CPU: %d threads", SDL_GetNumLogicalCPUCores());
#endif
    Mode desk = Desktop();
    LOGR("Desktop: %ux%u", desk.width, desk.height);
    LogSettings();
    for (char** e = environ; e && *e; e++)
        if (std::strncmp(*e, "XBE_", 4) == 0) LOGR("Environment: %s", *e);
}

namespace {
std::atomic<bool> g_shot_requested{false};
std::atomic<int64_t> g_shot_ms{0};
int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
}  // namespace
void RequestScreenshot() { g_shot_requested = true; }
bool TakeScreenshotRequest() { return g_shot_requested.exchange(false); }
bool ScreenshotJustSaved() { return g_shot_ms.load() && NowMs() - g_shot_ms.load() < 3000; }
// Screenshots beside the executable, as BMP (SDL's own writer)
void SaveScreenshot(std::vector<uint8_t> bgra, uint32_t w, uint32_t h) {
    std::error_code ec;
    auto dir = ExeDir() / "Screenshots";
    std::filesystem::create_directories(dir, ec);
    std::time_t now = std::time(nullptr);
    char name[64];
    std::strftime(name, sizeof(name), "%Y-%m-%d_%H.%M.%S.bmp", std::localtime(&now));
    SDL_Surface* s = SDL_CreateSurfaceFrom(int(w), int(h), SDL_PIXELFORMAT_BGRA32, bgra.data(), int(w * 4));
    if (s && SDL_SaveBMP(s, (dir / name).string().c_str())) {
        g_shot_ms = NowMs();
        LOGR("screenshot: %s", (dir / name).string().c_str());
    } else {
        LOGE("screenshot: %s", SDL_GetError());
    }
    SDL_DestroySurface(s);
}

#ifndef XBE_GAME_DYLIB  // otherwise platform/sdl/game_code_mac.cpp builds the code on the player's Mac
// the code linked in (a developer's build)
bool PrepareGameCode(const GameFiles&) { return true; }
int PrepareGameCodeHeadless(const GameFiles&) { return 0; }
#endif

}  // namespace app

// the wheel support is DirectInput's (core/wheel.cpp): none here, controllers only
namespace input {
void WheelInit(void*) {}
void WheelSetup() {}
bool WheelRead(float*, bool* steers) {
    if (steers) *steers = false;
    return false;
}
void WheelFeedback(const WheelFeel&, uint16_t, uint16_t) {}
WheelInfo Wheel() { return {}; }
void WheelTestForce(float) {}
}  // namespace input

int main(int argc, char** argv) {
    // --prepare-code: only the game's code built (or found current) and loaded, then out, with no window: the Mac
    // launcher's "Getting the game ready", which reads the progress lines it prints
    bool prepare = false;
    for (int i = 1; i < argc; i++) {
        if (!std::strcmp(argv[i], "--instance") && i + 1 < argc) setenv("INSTANCE", argv[++i], 1);
        else if (!std::strcmp(argv[i], "--prepare-code")) prepare = true;
        else if (argv[i][0] != '-') app::g_game_arg = argv[i];
    }
    SDL_SetHint(SDL_HINT_APP_NAME, app::Narrow(app::kGame.title).c_str());
    if (prepare) {
        logx::Init((app::ExeDir() / "logs").string(), app::kGame.log);
        app::Load();
        if (app::kGame.init) app::kGame.init();
        app::GameFiles game;
        if (!app::FindGame(game)) return 1;
        return app::PrepareGameCodeHeadless(game);
    }
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD | SDL_INIT_AUDIO)) {
        std::fprintf(stderr, "SDL failed to start: %s\n", SDL_GetError());
        return 1;
    }
    app::g_apply_event = SDL_RegisterEvents(2);
    app::g_quit_event = app::g_apply_event + 1;

    std::string log = app::kGame.log;
    if (app::Instance() > 1) log += "-" + std::to_string(app::Instance());
    logx::Init((app::ExeDir() / "logs").string(), log);
    app::Load();
    if (app::kGame.init) app::kGame.init();
    app::LogSystem();

    // the game: a folder or disc image named on the command line, else assets beside the executable or above it
    app::GameFiles game;
    if (!app::g_game_arg.empty()) {
        namespace fs = std::filesystem;
        fs::path arg = app::g_game_arg;
        std::error_code ec;
        if (fs::is_regular_file(arg, ec)) {
            auto disc = std::make_unique<kernel::Disc>();
            std::string error;
            if (!disc->Open(arg, error) || !disc->Load(IMAGE_XBE, game.xbe)) {
                LOGE("game: %s: %s", arg.string().c_str(), error.empty() ? "no " IMAGE_XBE : error.c_str());
                return 1;
            }
            kernel::MountDisc(std::move(disc));
            game.dir = arg.parent_path();
        } else {
            std::ifstream f(arg / IMAGE_XBE, std::ios::binary);
            game.xbe.assign(std::istreambuf_iterator<char>(f), {});
            game.dir = arg;
        }
        LOGR("Game: %s, sha1 %s", arg.string().c_str(), app::Sha1(game.xbe).c_str());
    } else if (!app::FindGame(game)) {
        return 1;
    }

    std::string title = app::Narrow(app::kGame.title);
    if (app::Instance()) title += " [" + std::to_string(app::Instance()) + "]";
    app::g_window = SDL_CreateWindow(title.c_str(), 1280, 720, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_METAL);
    if (!app::g_window) {
        LOGE("window: %s", SDL_GetError());
        return 1;
    }
    app::ApplyNow();
    SDL_ShowWindow(app::g_window);
    // the game's code: built from the player's disc at the first start (game_code_mac.cpp), else linked in
    if (!app::PrepareGameCode(game)) return 1;
    SDL_StartTextInput(app::g_window);  // characters for a title's on-screen keyboard (WM_CHAR)
    SDL_RaiseWindow(app::g_window);

    // the settings window's ImGui: events from this thread (Run), frames drawn by the renderer (gpu/vulkan.cpp)
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    {
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    }
    app::OverlayInit();
    ImGui_ImplSDL3_InitForVulkan(app::g_window);

    input::Init();
    if (app::kGame.window) app::kGame.window(app::g_window);
    std::string hdd = app::Instance() > 1 ? "hdd" + std::to_string(app::Instance()) : "hdd";
    if (!kernel::Boot(std::move(game.xbe), IMAGE_XBE, game.dir.string(), app::HddFolder(app::ExeDir() / hdd, app::g_window).string())) {
        MessageBoxW(app::g_window, L"The game failed to start, see the log in the logs folder.", app::kGame.short_title,
                    MB_ICONERROR);
        return 1;
    }
    app::Run();
    logx::Flush();
    kernel::Shutdown(0);
    return 0;
}
