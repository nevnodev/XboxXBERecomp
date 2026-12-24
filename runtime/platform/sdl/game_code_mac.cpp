// macOS: the recompiled game code built on the player's Mac at the first start, as app/game_code.cpp does on Windows,
// so a shared app carries none of it. xbe_recomp (in the app) translates the player's xbe to C++ in a work folder
// beside the app, Apple's clang (the Command Line Tools, which macOS offers to install when missing) compiles it,
// and the objects are linked into a dylib the runtime loads (cpu/dispatch.cpp). Finished objects are kept, so a
// closed game loses only the files in progress. Progress shows in the window title.
#ifdef XBE_GAME_DYLIB
#include <SDL3/SDL.h>

#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/machine.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include <toml++/toml.hpp>

#include "app/app.h"
#include "core/log.h"
#include "core/speech.h"
#include "image_symbols.h"

extern char** environ;

namespace dispatch {
bool Load(const std::filesystem::path& dylib);  // cpu/dispatch.cpp
}

namespace app {

namespace {

namespace fs = std::filesystem;

// the app's compiler folder: xbe_recomp, the game's configs, the XDK layouts and the headers the code includes
fs::path CompilerDir() {
    const char* base = SDL_GetBasePath();  // Contents/Resources/ inside the bundle
    return fs::path(base ? base : ".") / "compiler";
}
// beside the app, as the Windows build's compiler folder is beside the exe
const char* Arch();
// one of each for Apple silicon and Intel (this app's x86_64 half, Rosetta included)
fs::path WorkDir() { return ExeDir() / "game code" / (std::string("work-") + Arch()); }
fs::path CodeDylib() { return ExeDir() / "game code" / (std::string(kGame.log) + "-" + Arch() + ".dylib"); }
fs::path StampFile() { return WorkDir() / "built.txt"; }
fs::path CompileLog() { return ExeDir() / "logs" / "compile.log"; }

const char* Arch() {
#ifdef __aarch64__
    return "arm64";
#else
    return "x86_64";
#endif
}

// what the code was built from: this executable and the player's xbe
std::string Stamp(const std::vector<uint8_t>& xbe) {
    char self[4096] = {};
    uint32_t n = sizeof self;
    std::string stamp = Arch();
    struct stat st {};
    if (_NSGetExecutablePath(self, &n) == 0 && stat(self, &st) == 0)
        stamp += " " + std::to_string(st.st_size) + " " + std::to_string(st.st_mtimespec.tv_sec);
    return stamp + " " + Sha1(xbe);
}

bool Current(const std::string& stamp) {
    std::error_code ec;
    if (!fs::exists(CodeDylib(), ec)) return false;
    std::ifstream f(StampFile());
    std::string line;
    return std::getline(f, line) && line == stamp;
}

// a program run with its output in the compile log; its exit status (-1 when it could not start)
// out: where its standard output goes, else the compile log with its errors
pid_t Start(const std::vector<std::string>& args, const fs::path& dir, const fs::path& out = {}) {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 2, CompileLog().c_str(), O_WRONLY | O_APPEND | O_CREAT, 0644);
    if (out.empty()) posix_spawn_file_actions_adddup2(&fa, 2, 1);
    else posix_spawn_file_actions_addopen(&fa, 1, out.c_str(), O_WRONLY | O_TRUNC | O_CREAT, 0644);
    posix_spawn_file_actions_addchdir_np(&fa, dir.c_str());
    std::vector<char*> argv;
    for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    // the tools run natively: under Rosetta a child would start as x86_64 too, and the Command Line Tools' x86_64
    // half cannot load on Apple silicon
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    cpu_type_t prefs[2] = {CPU_TYPE_ARM64, CPU_TYPE_X86_64};
    size_t set = 0;
    posix_spawnattr_setbinpref_np(&attr, 2, prefs, &set);
    pid_t pid = -1;
    int rc = posix_spawn(&pid, argv[0], &fa, &attr, argv.data(), environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&fa);
    return rc == 0 ? pid : -1;
}

int Wait(pid_t pid) {
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int Run(const std::vector<std::string>& args, const fs::path& dir, const fs::path& out = {}) {
    return Wait(Start(args, dir, out));
}

// the Command Line Tools' clang; macOS offers to install them when they are missing
bool HaveCompiler() { return Run({"/usr/bin/xcode-select", "-p"}, ExeDir()) == 0; }

uint32_t PartitionCount(const fs::path& config) {
    // the hand-kept config includes the generated one that holds [xbe] partitions
    std::vector<fs::path> files{config};
    for (size_t i = 0; i < files.size(); i++) {
        try {
            toml::table t = toml::parse_file(files[i].string());
            if (auto p = t["xbe"]["partitions"].value<int64_t>()) return uint32_t(*p);
            if (toml::array* inc = t["includes"].as_array())
                for (auto& e : *inc)
                    if (auto name = e.value<std::string>()) files.push_back(files[i].parent_path() / *name);
        } catch (const toml::parse_error&) {
        }
    }
    return 0;
}

// the hand-kept config that names the game code library, as app/game_code.cpp picks it
fs::path Config() {
    std::error_code ec;
    for (auto& e : fs::directory_iterator(CompilerDir() / "config", ec)) {
        try {
            toml::table t = toml::parse_file(e.path().string());
            if (t["xbe"]["library"]) return e.path();
        } catch (const toml::parse_error&) {
        }
    }
    return {};
}

// --prepare-code (the Mac launcher): no window, boxes or speech; what happens printed as lines the launcher reads:
// "progress <percent> <what>", "error <what>", "need-command-line-tools", "ready"
bool g_headless = false;
void Report(const std::string& line) {
    if (!g_headless) return;
    std::printf("%s\n", line.c_str());
    std::fflush(stdout);
}
void Say(const std::string& text) {
    if (!g_headless) speech::Say(text);
}

void SetTitle(const std::string& text) {
    if (auto* w = static_cast<SDL_Window*>(Window())) SDL_SetWindowTitle(w, text.c_str());
}

bool Fail(const std::string& what) {
    LOGE("Game code: %s", what.c_str());
    std::string text = what + "\n\nThe details are in logs/compile.log beside the app.";
    Report("error " + what);
    if (g_headless || std::getenv("XBE_QUIET_BUILD")) return false;  // tests: no box left waiting for a click
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Fight Night Round 2", text.c_str(),
                             static_cast<SDL_Window*>(Window()));
    return false;
}

bool Build(const std::vector<uint8_t>& xbe, const std::string& stamp) {
    std::error_code ec;
    fs::create_directories(WorkDir(), ec);
    fs::create_directories(ExeDir() / "logs", ec);
    if (ec) return Fail("The folder the game is in cannot be written to. Move it somewhere you can write to, such as Documents.");
    const fs::path config = Config();
    if (config.empty() || !fs::exists(CompilerDir() / "xbe_recomp", ec)) return Fail("The app is missing its compiler files.");
    const char* had = Window() ? SDL_GetWindowTitle(static_cast<SDL_Window*>(Window())) : nullptr;
    const std::string title = had ? had : "";
    // 1: the player's xbe to C++
    SetTitle(title + " - reading your disc's code");
    Say("Preparing the game from your disc. Reading its code.");
    Report("progress 0 Reading your disc's code");  // VoiceOver, as the Windows build window
    const fs::path work = WorkDir();
    std::ofstream(work / IMAGE_XBE, std::ios::binary).write(reinterpret_cast<const char*>(xbe.data()), std::streamsize(xbe.size()));
    if (Run({(CompilerDir() / "xbe_recomp").string(), config.string(), (work / IMAGE_XBE).string(), work.string(), "--xdk",
             (CompilerDir() / "xdk").string()},
            work) != 0)
        return Fail("Reading the game's code from your disc failed.");
    // 2: each file compiled, as many at once as there are cores, the biggest first; a finished object is kept
    std::vector<std::string> names{"x86_func_mapping"};
    for (uint32_t i = 0, n = PartitionCount(config); i < n; i++) names.push_back("x86_recomp." + std::to_string(i));
    std::vector<std::pair<uintmax_t, std::string>> jobs;
    const fs::file_time_type shared = fs::last_write_time(work / "x86_recomp_shared.h", ec);
    for (const std::string& name : names) {
        fs::path src = work / (name + ".cpp"), obj = work / (name + ".o");
        fs::file_time_type built = fs::last_write_time(obj, ec);
        if (!ec && built > shared && built > fs::last_write_time(src, ec)) continue;
        jobs.push_back({fs::file_size(src, ec), name});
    }
    std::sort(jobs.rbegin(), jobs.rend());
    const size_t slots = std::max(1u, std::thread::hardware_concurrency());
    LOGR("Game code: compiling %zu files, %zu at a time", jobs.size(), slots);
    const fs::path include = CompilerDir() / "include";
    std::vector<std::pair<pid_t, std::string>> running;
    size_t next = 0, done = 0;
    auto finish = [&](size_t i) {
        int rc = Wait(running[i].first);
        std::string name = running[i].second;
        running.erase(running.begin() + long(i));
        if (rc != 0) return false;
        fs::rename(work / (name + ".o.tmp"), work / (name + ".o"), ec);
        done++;
        const size_t percent = done * 100 / std::max<size_t>(jobs.size(), 1);
        SetTitle(title + " - preparing the game, " + std::to_string(percent) + "%");
        Report("progress " + std::to_string(5 + percent * 90 / 100) + " Building the game's code");
        static size_t said = 0;  // every quarter
        if (percent / 25 > said / 25 && percent < 100) said = percent, Say("Building, " + std::to_string(percent / 25 * 25) + " percent.");
        return !ec;
    };
    while (next < jobs.size() || !running.empty()) {
        while (running.size() < slots && next < jobs.size()) {
            const std::string& name = jobs[next++].second;
            pid_t pid = Start({"/usr/bin/clang++", "-arch", Arch(), "-std=c++20", "-O2", "-fno-strict-aliasing", "-w",
                               "-DNDEBUG", "-mmacosx-version-min=13.0", "-I", include.string(), "-I", work.string(), "-c",
                               name + ".cpp", "-o", name + ".o.tmp"},
                              work);
            if (pid < 0) return Fail("The compiler could not be started.");
            running.push_back({pid, name});
        }
        if (!finish(0)) return Fail("Compiling the game's code failed.");
    }
    // 3: one dylib, its calls into the runtime found in this executable when it is loaded. Only the functions this
    // executable overrides stay exported (weak, so dyld takes the executable's): every other call between the code's
    // functions is then a direct call, not one through dyld's stubs (twice as slow: the intro movie took 76 s for 36)
    SetTitle(title + " - finishing");
    Report("progress 96 Finishing");
    {
        char self[4096] = {};
        uint32_t n = sizeof self;
        _NSGetExecutablePath(self, &n);
        const fs::path syms = work / "overrides.txt";
        if (Run({"/usr/bin/nm", "-gU", "-arch", Arch(), self}, work, syms) != 0)
            return Fail("Listing the app's own functions failed.");
        // the code's own sub_ names, for the overrides of functions it has (the executable has more: HLE for
        // functions another game's code holds)
        const fs::path defined = work / "defined.txt";
        std::vector<std::string> nm{"/usr/bin/nm", "-gUj"};
        for (const std::string& name : names) nm.push_back(name + ".o");
        if (Run(nm, work, defined) != 0) return Fail("Listing the code's functions failed.");
        std::unordered_set<std::string> code;
        {
            std::ifstream d(defined);
            for (std::string line; std::getline(d, line);)
                if (line.rfind("_sub_", 0) == 0) code.insert(line);
        }
        std::ifstream in(syms);
        std::ofstream out(work / "exports.txt");
        out << "_X86*\n___imp__*\n";
        for (std::string line; std::getline(in, line);) {
            size_t at = line.rfind(' ');
            std::string name = at == std::string::npos ? line : line.substr(at + 1);
            if (name.rfind("_sub_", 0) == 0 && code.count(name)) out << name << "\n";
        }
    }
    std::vector<std::string> link{"/usr/bin/clang++", "-arch", Arch(), "-dynamiclib", "-undefined", "dynamic_lookup",
                                  "-mmacosx-version-min=13.0", "-Wl,-exported_symbols_list,exports.txt",
                                  "-o", CodeDylib().string()};
    for (const std::string& name : names) link.push_back(name + ".o");
    if (Run(link, work) != 0) return Fail("Linking the game's code failed.");
    std::ofstream(StampFile()) << stamp << "\n";
    SetTitle(title);
    Say("The game is ready.");
    LOGR("Game code: built %s", CodeDylib().string().c_str());
    return true;
}

}  // namespace

bool PrepareGameCode(const GameFiles& game) {
    const std::string stamp = Stamp(game.xbe);
    if (!Current(stamp)) {
        LOGR("Game code: building it from %s (%s)", IMAGE_XBE, stamp.c_str());
        if (!HaveCompiler()) {
            // the system's offer to install them, then the player starts the game again
            Run({"/usr/bin/xcode-select", "--install"}, ExeDir());
            Report("need-command-line-tools");
            if (g_headless) return false;
            SDL_ShowSimpleMessageBox(
                SDL_MESSAGEBOX_INFORMATION, "Fight Night Round 2",
                "The first start builds the game's code from your disc, which needs Apple's Command Line Tools.\n\n"
                "Install them in the window macOS has opened, then start the game again.",
                static_cast<SDL_Window*>(Window()));
            return false;
        }
        if (!g_headless && !std::getenv("XBE_QUIET_BUILD"))  // tests: no box to click
            SDL_ShowSimpleMessageBox(
            SDL_MESSAGEBOX_INFORMATION, "Fight Night Round 2",
            "The first start builds the game's code from your disc. This takes a minute or two; the window's title shows "
            "how far it is. Later starts begin at once.",
            static_cast<SDL_Window*>(Window()));
        if (!Build(game.xbe, stamp)) return false;
    }
    if (!dispatch::Load(CodeDylib())) return Fail("The game's code could not be loaded. Delete the \"game code\" folder beside the app and start the game again.");
    return true;
}

int PrepareGameCodeHeadless(const GameFiles& game) {
    g_headless = true;
    if (!PrepareGameCode(game)) return 1;
    Report("ready");
    return 0;
}

}  // namespace app
#endif  // XBE_GAME_DYLIB
