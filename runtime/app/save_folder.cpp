// The saves somewhere other than beside the exe: save_folder.txt beside it names a folder (one Google Drive or another
// sync tool keeps the same on a laptop and a desktop) that is used as the emulated hard disk in place of hdd. A
// missing folder (the drive not mounted, the sync app not running) is said, never quietly replaced by fresh saves:
// the player chooses this PC's own saves for the session or quits. An empty folder offers this PC's saves copied in.
// While a game plays from it, in-use.txt there names the computer; another computer starting then is told, and can play
// on its own saves for that session so the two never write the same files.
#include <windows.h>

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#ifndef _WIN32
#include <unistd.h>
#endif

#include "app/app.h"
#include "core/log.h"

namespace app {
namespace fs = std::filesystem;
namespace {

fs::path g_lock;       // in-use.txt we wrote
std::string g_lock_text;

std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t' || s.back() == '"'))
        s.pop_back();
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '"')) a++;
    return s.substr(a);
}

std::string ComputerName() {
#ifdef _WIN32
    if (const char* n = std::getenv("COMPUTERNAME"); n && *n) return n;
#else
    char n[256] = {};
    if (gethostname(n, sizeof n - 1) == 0 && n[0]) return n;
#endif
    return "this computer";
}

bool Ask(void* window, const std::string& text) {
    const std::wstring w = fs::path(fs::u8path(text)).wstring();
    return MessageBoxW(static_cast<HWND>(window), w.c_str(), kGame.short_title, MB_YESNO | MB_ICONWARNING) == IDYES;
}

bool Empty(const fs::path& p) {
    std::error_code ec;
    return !fs::exists(p, ec) || fs::is_empty(p, ec);
}

void Unlock() {
    if (g_lock.empty()) return;
    std::ifstream in(g_lock);
    std::string have((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    std::error_code ec;
    if (have == g_lock_text) fs::remove(g_lock, ec);
    g_lock.clear();
}

}  // namespace

fs::path HddFolder(const fs::path& local, void* window) {
    if (Instance() > 1) return local;  // a test copy keeps its own
    const fs::path file = ExeDir() / "save_folder.txt";
    std::error_code ec;
    if (!fs::exists(file, ec)) {
        std::ofstream(file) << "# Where the game keeps its saves. Put a folder's full path on a line of its own below (no #), such as\n"
                               "#   G:\\My Drive\\FightNight2 saves\n"
                               "# to keep them in a folder Google Drive (or another sync app) shares between your computers.\n"
                               "# With no path, the saves stay in the hdd folder beside the game. An empty folder is offered\n"
                               "# this computer's saves the first time.\n";
        return local;
    }
    std::ifstream in(file);
    std::string line, path;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (!line.empty() && line[0] != '#') {
            path = line;
            break;
        }
    }
    if (path.empty()) return local;
    const fs::path chosen = fs::u8path(path);
    if (!fs::exists(chosen, ec)) {
        if (!chosen.has_parent_path() || !fs::exists(chosen.parent_path(), ec)) {
            LOGR("save folder: %s is not there", path.c_str());
            if (!Ask(window, "The save folder named in save_folder.txt isn't there:\n" + path +
                                 "\n\n(Is the drive connected, or Google Drive running?)\n\nYes: play with the saves on this "
                                 "computer this time.\nNo: quit, to try again once the folder is there."))
                std::exit(0);
            return local;
        }
        fs::create_directories(chosen, ec);
    }
    if (Empty(chosen) && !Empty(local) &&
        Ask(window, "The save folder " + path + " is empty.\n\nCopy this computer's saves into it now? (No: start it "
                    "empty; this computer's saves stay in the hdd folder.)")) {
        fs::copy(local, chosen, fs::copy_options::recursive | fs::copy_options::skip_existing, ec);
        LOGR("save folder: this computer's saves copied in%s", ec ? (" (" + ec.message() + ")").c_str() : "");
    }
    const fs::path lock = chosen / "in-use.txt";
    const std::string me = ComputerName();
    if (fs::exists(lock, ec)) {
        std::ifstream l(lock);
        std::string who, since;
        std::getline(l, who);
        std::getline(l, since);
        who = Trim(who);
        if (!who.empty() && who != me &&
            Ask(window, "Your saves look in use on " + who + (since.empty() ? "" : " (since " + Trim(since) + ")") +
                            ", or it closed without tidying up.\n\nYes: play with the saves on this computer this time, so "
                            "the two never write the same files.\nNo: use the shared saves anyway.")) {
            LOGR("save folder: in use on %s, this computer's own saves this time", who.c_str());
            return local;
        }
    }
    const std::time_t now = std::time(nullptr);
    char when[64] = {};
    std::strftime(when, sizeof when, "%Y-%m-%d %H:%M", std::localtime(&now));
    g_lock_text = me + "\n" + when + "\n";
    std::ofstream(lock, std::ios::binary) << g_lock_text;
    g_lock = lock;
    std::atexit(Unlock);
    LOGR("save folder: %s (save_folder.txt)", path.c_str());
    return chosen;
}

}  // namespace app
