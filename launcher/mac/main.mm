// The Mac launcher: the Windows launcher's sections (Game, Manage, Log) in a window of the Mac's own controls, so
// VoiceOver reads every one of them as it reads any Mac app (win/ draws its own and speaks through NVDA instead).
// What it does is the Windows launcher's for a game the update feed hands out prebuilt (core/feed.h): the player's
// disc checked (core/game.h), the game's Mac app downloaded from the feed and checked by its signed SHA-256, the
// game's code built on this Mac by the app itself (--prepare-code, platform/sdl/game_code_mac.cpp), then Play.
// A controller moves through it too: the d-pad from control to control (VoiceOver follows), A presses, B goes back
// to the section tabs, LB and RB change section.
#import <Cocoa/Cocoa.h>
#import <GameController/GameController.h>

#include <atomic>
#include <chrono>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "core/feed.h"
#include "core/game.h"
#include "core/hash.h"
#include "core/net.h"
#include "core/platform.h"
#include "core/util.h"

namespace fs = std::filesystem;
using namespace launcher;
using json = nlohmann::json;

// ---------------------------------------------------------------------------------------------------------------
// the work, on a thread of its own; the window shows its status

namespace {

NSString* NS(const std::string& s) { return [NSString stringWithUTF8String:s.c_str()] ?: @""; }
std::string Str(NSString* s) { return s ? std::string(s.UTF8String) : std::string(); }

std::string Megabytes(uint64_t bytes) {
    char b[32];
    std::snprintf(b, sizeof b, "%.0f MB", double(bytes) / (1024.0 * 1024.0));
    return b;
}
uint64_t FolderBytes(const fs::path& dir) {
    uint64_t n = 0;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        if (it->is_regular_file(ec) && !it->is_symlink(ec)) n += it->file_size(ec);
    return n;
}

struct Status {
    std::string step;     // "Downloading the game"
    std::string detail;   // "12 of 33 MB"
    double fraction = -1;  // -1: no bar
};

struct Work {
    GameConfig game;
    std::string own_version;  // this launcher's (its bundle's CFBundleShortVersionString)
    fs::path self;            // this launcher's bundle
    fs::path root;            // <short> beside it: play, downloads, backups, launcher.json, launcher.log
    std::unique_ptr<Http> http = MakeHttp();
    std::unique_ptr<Platform> platform = MakePlatform();
    Feed feed;
    std::string feed_text;  // the feed file built in (Contents/Resources)

    json saved;  // launcher.json
    GameCheck copy;

    std::atomic<bool> busy{false}, cancel{false};
    std::thread worker;
    std::mutex lock;
    Status status;
    std::string error, done;
    std::deque<std::string> log;
    std::function<void()> changed;  // the window's refresh, called on any thread

    // what the start's check found
    bool checked = false;
    bool game_update = false, launcher_update = false, later = false;

    fs::path Play() const { return root / "play"; }
    fs::path App() const { return Play() / (game.exe + ".app"); }
    fs::path Exe() const { return App() / "Contents" / "MacOS" / game.exe; }
    bool Installed() const {
        std::error_code ec;
        return fs::exists(Exe(), ec);
    }
    bool Built() const { return Installed() && saved.value("ready", false); }

    void Log(const std::string& line) {
        char t[32];
        std::time_t now = std::time(nullptr);
        std::strftime(t, sizeof t, "%H:%M:%S", std::localtime(&now));
        {
            std::lock_guard l(lock);
            log.push_back(std::string(t) + "  " + line);
            if (log.size() > 2000) log.pop_front();
        }
        std::ofstream(root / "launcher.log", std::ios::app) << t << "  " << line << "\n";
        if (changed) changed();
    }
    void Say(const std::string& step, const std::string& detail = {}, double fraction = -1) {
        {
            std::lock_guard l(lock);
            status = {step, detail, fraction};
        }
        if (changed) changed();
    }
    void Save() {
        std::ofstream(root / "launcher.json") << saved.dump(2);
    }
    void Load() {
        std::ifstream f(root / "launcher.json");
        saved = json::parse(f, nullptr, false);
        if (!saved.is_object()) saved = json::object();
        if (saved.contains("disc")) {
            copy = CheckGame(game, PathOf(saved["disc"].get<std::string>()));
            if (!copy.ok) Log("your game: " + saved["disc"].get<std::string>() + ": " + copy.error);
        }
    }
    bool CheckAtStart() const { return saved.value("check_updates", true); }
    bool PlayAtStart() const { return saved.value("play_at_start", false); }

    void Start(std::function<bool(std::string&)> job, std::string done_text) {
        if (busy) return;
        if (worker.joinable()) worker.join();
        busy = true;
        cancel = false;
        {
            std::lock_guard l(lock);
            error.clear();
            done.clear();
            status = {};
        }
        if (changed) changed();
        worker = std::thread([this, job, done_text] {
            std::string e;
            bool ok = job(e);
            {
                std::lock_guard l(lock);
                if (!ok) error = e == "cancelled" ? "Stopped. Press the button again to carry on where it left off." : e;
                else done = done_text;
                status = {};
            }
            if (!ok) Log("stopped: " + e);
            busy = false;
            if (changed) changed();
        });
    }

    // the feed's latest.json, and what is new in it
    bool Check(std::string& e) {
        if (!feed.ok) {
            e = "This launcher has no update feed to get the game from.";
            return false;
        }
        Say("Looking for a new version");
        if (!FetchFeed(*http, feed, e)) {
            Log("update feed: " + (e.empty() ? std::string("no answer") : e));
            if (e.empty()) e = "The update server did not answer. Check your internet connection and try again.";
            return false;
        }
        Log("update feed: version " + feed.version);
        game_update = feed.package.Present() && feed.package.sha256 != saved.value("package_sha256", std::string());
        launcher_update = feed.launcher.Present() &&
                          feed.launcher.name != game.short_name + "Launcher-mac-" + own_version + ".zip";
        checked = true;
        return true;
    }

    // saves and settings copied before an update (the Windows launcher's backups folder)
    bool BackUp(std::string& e) {
        if (!Installed()) return true;
        char t[32];
        std::time_t now = std::time(nullptr);
        std::strftime(t, sizeof t, "%Y-%m-%d %H.%M.%S", std::localtime(&now));
        const fs::path to = root / "backups" / (std::string(t) + " before " + feed.version);
        std::error_code ec;
        fs::create_directories(to, ec);
        for (const auto& entry : fs::directory_iterator(Play(), ec)) {
            const std::string n = entry.path().filename().string();
            if (entry.is_regular_file(ec) && n != ".DS_Store") fs::copy_file(entry.path(), to / n, fs::copy_options::overwrite_existing, ec);
            else if (n == "hdd") fs::copy(entry.path(), to / n, fs::copy_options::recursive, ec);
            if (ec) {
                e = "Your saves could not be backed up (" + ec.message() + "), so nothing was changed.";
                return false;
            }
        }
        Log("backed up the saves and settings to " + U8(to));
        return true;
    }

    // play/assets: the player's game, as the app looks for it beside itself
    bool PlaceGame(std::string& e) {
        std::error_code ec;
        const fs::path assets = Play() / "assets";
        if (fs::is_symlink(assets, ec)) fs::remove(assets, ec);
        else fs::remove_all(assets, ec);
        if (copy.iso) {
            fs::create_directories(assets, ec);
            fs::create_symlink(copy.path, assets / copy.path.filename(), ec);
        } else {
            fs::create_directory_symlink(copy.path, assets, ec);
        }
        if (ec) e = "Your game could not be linked into the game's folder: " + ec.message();
        return !ec;
    }

    // the game's Mac app from the feed, in place of the one in play (saves, settings and the rest kept)
    bool Install(std::string& e) {
        const fs::path downloads = root / "downloads";
        std::error_code ec;
        fs::create_directories(downloads, ec);
        const fs::path zip = downloads / feed.package.name;
        Log("downloading " + feed.Url(feed.package));
        if (!Download(*http, feed.Url(feed.package), zip, feed.package.sha256, feed.package.size,
                      [&](uint64_t got, uint64_t total) {
                          if (!total) total = feed.package.size;
                          Say("Downloading the game", Megabytes(got) + " of " + Megabytes(total), total ? double(got) / double(total) : -1);
                      },
                      &cancel, e)) {
            if (cancel) e = "cancelled";
            return false;
        }
        if (!BackUp(e)) return false;
        Say("Unpacking the game");
        const fs::path fresh = root / "updates" / "new", old = root / "updates" / "old";
        fs::remove_all(fresh, ec);
        fs::remove_all(old, ec);
        fs::create_directories(fresh, ec);
        fs::create_directories(old, ec);
        // ditto keeps what a zip of an app holds that a plain unzip loses (the executable bits, links)
        if (platform->Run({"/usr/bin/ditto", "-x", "-k", U8(zip), U8(fresh)}, root, {}, [&](const std::string& l) { Log(l); }, nullptr) != 0 ||
            !fs::exists(fresh / App().filename(), ec)) {
            e = "The download could not be unpacked.";
            return false;
        }
        platform->Run({"/usr/bin/xattr", "-dr", "com.apple.quarantine", U8(fresh / App().filename())}, root, {}, nullptr, nullptr);
        fs::create_directories(Play(), ec);
        if (fs::exists(App(), ec)) fs::rename(App(), old / App().filename(), ec);
        fs::rename(fresh / App().filename(), App(), ec);
        if (ec) {
            e = "The new version could not be put in place: " + ec.message();
            return false;
        }
        fs::remove_all(old, ec);
        fs::remove(zip, ec);
        saved["package_sha256"] = feed.package.sha256;
        saved["version"] = feed.version;
        saved["ready"] = false;
        Save();
        Log("installed version " + feed.version);
        return true;
    }

    // the game's code, built from the player's disc by the app itself
    bool Prepare(std::string& e) {
        Say("Building the game's code", "", 0);
        std::string failed;
        bool tools = false;
        const int rc = platform->Run({U8(Exe()), "--prepare-code"}, Play(), {{"FN2_NO_UPDATE_CHECK", "1"}},
                                     [&](const std::string& l) {
                                         if (l.rfind("progress ", 0) == 0) {
                                             char* rest = nullptr;
                                             long pct = std::strtol(l.c_str() + 9, &rest, 10);
                                             std::string what = rest && *rest ? rest + 1 : "";
                                             Say(what.empty() ? "Building the game's code" : what, std::to_string(pct) + "%", pct / 100.0);
                                         } else if (l.rfind("error ", 0) == 0) {
                                             failed = l.substr(6);
                                         } else if (l == "need-command-line-tools") {
                                             tools = true;
                                         } else if (l.find("Game code:") != std::string::npos) {
                                             Log(l.substr(l.find("Game code:")));
                                         }
                                     },
                                     &cancel);
        if (cancel) {
            e = "cancelled";
            return false;
        }
        if (tools) {
            e = "Building the game's code needs Apple's Command Line Tools. Install them in the window macOS has opened, "
                "then press the button again.";
            return false;
        }
        if (rc != 0) {
            e = (failed.empty() ? std::string("Building the game's code failed.") : failed) +
                " The details are in the game folder's logs (Manage, Open the game's folder).";
            return false;
        }
        saved["ready"] = true;
        Save();
        return true;
    }

    bool GetReady(std::string& e) {
        if (!copy.ok) {
            e = "Choose your game first.";
            return false;
        }
        if (!feed.fetched && !Check(e)) return false;
        if (!Installed() || game_update) {
            if (!feed.package.Present()) {
                e = "The update server has no game to download yet.";
                return false;
            }
            if (!Install(e)) return false;
            game_update = false;
        }
        if (!PlaceGame(e)) return false;
        return Prepare(e);
    }

    // this launcher from the feed, in place of itself, then started again
    bool UpdateSelf(std::string& e) {
        const fs::path downloads = root / "downloads";
        std::error_code ec;
        fs::create_directories(downloads, ec);
        const fs::path zip = downloads / feed.launcher.name;
        if (!Download(*http, feed.Url(feed.launcher), zip, feed.launcher.sha256, feed.launcher.size,
                      [&](uint64_t got, uint64_t total) {
                          if (!total) total = feed.launcher.size;
                          Say("Downloading the new launcher", Megabytes(got) + " of " + Megabytes(total), total ? double(got) / double(total) : -1);
                      },
                      &cancel, e)) {
            if (cancel) e = "cancelled";
            return false;
        }
        const fs::path fresh = root / "updates" / "launcher";
        fs::remove_all(fresh, ec);
        fs::create_directories(fresh, ec);
        if (platform->Run({"/usr/bin/ditto", "-x", "-k", U8(zip), U8(fresh)}, root, {}, nullptr, nullptr) != 0) {
            e = "The new launcher could not be unpacked.";
            return false;
        }
        fs::path app;
        for (const auto& entry : fs::directory_iterator(fresh, ec))
            if (entry.path().extension() == ".app") app = entry.path();
        if (app.empty()) {
            e = "The download holds no launcher.";
            return false;
        }
        platform->Run({"/usr/bin/xattr", "-dr", "com.apple.quarantine", U8(app)}, root, {}, nullptr, nullptr);
        const fs::path old = root / "updates" / "old launcher";
        fs::remove_all(old, ec);
        fs::create_directories(old, ec);
        fs::rename(self, old / self.filename(), ec);
        if (!ec) fs::rename(app, self, ec);
        if (ec) {
            std::error_code back;
            fs::rename(old / self.filename(), self, back);
            e = "The new launcher could not be put in place: " + ec.message();
            return false;
        }
        fs::remove(zip, ec);
        Log("launcher updated (" + feed.launcher.name + "): starting the new one");
        platform->Run({"/usr/bin/open", "-n", U8(self)}, root, {}, nullptr, nullptr);
        dispatch_async(dispatch_get_main_queue(), ^{ [NSApp terminate:nil]; });
        return true;
    }

    // the build's own files (148 MB of C++ and objects); the built code and its stamp stay, so the game still starts
    uint64_t BuildFilesBytes() const {
        uint64_t n = 0;
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(Play() / "game code", ec))
            if (entry.is_directory(ec) && entry.path().filename().string().rfind("work-", 0) == 0)
                for (const auto& f : fs::directory_iterator(entry.path(), ec))
                    if (f.path().filename() != "built.txt") n += fs::file_size(f.path(), ec);
        return n;
    }
    bool RemoveBuildFiles(std::string&) {
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(Play() / "game code", ec))
            if (entry.is_directory(ec) && entry.path().filename().string().rfind("work-", 0) == 0)
                for (const auto& f : fs::directory_iterator(entry.path(), ec))
                    if (f.path().filename() != "built.txt") fs::remove_all(f.path(), ec);
        Log("removed the build's files");
        return true;
    }
    bool BuildAgain(std::string& e) {
        std::error_code ec;
        fs::remove_all(Play() / "game code", ec);
        saved["ready"] = false;
        Save();
        if (!PlaceGame(e)) return false;
        return Prepare(e);
    }
};

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// the window: the Mac's own controls, which VoiceOver reads with nothing more

// a heading VoiceOver lists in its rotor, as a web page's
@interface HeadingCell : NSTextFieldCell
@end
@implementation HeadingCell
- (NSAccessibilityRole)accessibilityRole {
    return @"AXHeading";
}
- (NSString*)accessibilityRoleDescription {
    return @"heading";
}
@end
@interface Heading : NSTextField
@end
@implementation Heading
+ (Class)cellClass {
    return HeadingCell.class;
}
- (NSAccessibilityRole)accessibilityRole {
    return @"AXHeading";
}
@end

// a button the d-pad, Tab and VoiceOver can all reach, whatever the Mac's keyboard navigation setting
@interface FocusButton : NSButton
@end
@implementation FocusButton
- (BOOL)canBecomeKeyView {
    return !self.hidden && self.enabled;
}
- (BOOL)acceptsFirstResponder {
    return YES;
}
@end

@interface Launcher : NSObject <NSApplicationDelegate, NSWindowDelegate, NSTabViewDelegate>
@end

@implementation Launcher {
    Work _w;
    NSWindow* _window;
    NSTabView* _tabs;
    // Game
    NSTextField *_newHead, *_newText, *_gameText, *_readyHead, *_readyText, *_playNote;
    FocusButton *_updateLauncher, *_whatsNew, *_later, *_choose, *_getReady, *_play, *_playAtStart, *_checkAtStart, *_lookNow;
    NSStackView* _gameStack;
    // Manage
    NSTextField *_installText, *_spaceText;
    FocusButton *_openGame, *_openLog, *_openBackups, *_removeBuild, *_buildAgain;
    // Log
    NSTextView* _logView;
    size_t _logShown;
    // the footer
    NSTextField* _statusText;
    NSProgressIndicator* _bar;
    FocusButton* _stop;
    // what was said last (VoiceOver announcements)
    std::string _saidStep, _saidOutcome;
    int _saidQuarter;
    bool _autoPlay;
    int _test;
    NSRunningApplication* _game;
    // the controller
    NSTimer* _pad;
    uint32_t _held;
    double _repeatAt;
}

static NSTextField* Text(NSString* s) {
    NSTextField* t = [NSTextField wrappingLabelWithString:s];
    t.selectable = NO;
    t.preferredMaxLayoutWidth = 640;
    return t;
}
static Heading* Head(NSString* s) {
    Heading* h = [[Heading alloc] init];
    h.stringValue = s;
    h.bezeled = NO;
    h.drawsBackground = NO;
    h.editable = NO;
    h.selectable = NO;
    h.font = [NSFont boldSystemFontOfSize:15];
    return h;
}
- (FocusButton*)button:(NSString*)title action:(SEL)action {
    FocusButton* b = [FocusButton buttonWithTitle:title target:self action:action];
    b.bezelStyle = NSBezelStyleRounded;
    return b;
}
- (FocusButton*)check:(NSString*)title action:(SEL)action {
    FocusButton* b = [FocusButton checkboxWithTitle:title target:self action:action];
    return b;
}
static NSStackView* Row(NSArray<NSView*>* views) {
    NSStackView* r = [NSStackView stackViewWithViews:views];
    r.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    r.spacing = 8;
    return r;
}
static NSStackView* Column(NSArray<NSView*>* views) {
    NSStackView* c = [NSStackView stackViewWithViews:views];
    c.orientation = NSUserInterfaceLayoutOrientationVertical;
    c.alignment = NSLayoutAttributeLeading;
    c.spacing = 10;
    c.edgeInsets = NSEdgeInsetsMake(16, 20, 16, 20);
    c.detachesHiddenViews = YES;
    return c;
}
static NSView* Scrolled(NSStackView* stack) {
    NSScrollView* s = [[NSScrollView alloc] init];
    s.hasVerticalScroller = YES;
    s.drawsBackground = NO;
    NSClipView* clip = s.contentView;
    stack.translatesAutoresizingMaskIntoConstraints = NO;
    // flipped, so the page starts at the top
    NSView* doc = [[NSView alloc] init];
    s.documentView = doc;
    doc.translatesAutoresizingMaskIntoConstraints = NO;
    [doc addSubview:stack];
    [NSLayoutConstraint activateConstraints:@[
        [doc.leadingAnchor constraintEqualToAnchor:clip.leadingAnchor], [doc.trailingAnchor constraintEqualToAnchor:clip.trailingAnchor],
        [doc.topAnchor constraintEqualToAnchor:clip.topAnchor],
        [stack.leadingAnchor constraintEqualToAnchor:doc.leadingAnchor], [stack.trailingAnchor constraintEqualToAnchor:doc.trailingAnchor],
        [stack.topAnchor constraintEqualToAnchor:doc.topAnchor], [stack.bottomAnchor constraintEqualToAnchor:doc.bottomAnchor]
    ]];
    return s;
}

- (void)applicationDidFinishLaunching:(NSNotification*)note {
    NSBundle* bundle = NSBundle.mainBundle;
    std::string error;
    {
        NSString* gj = [bundle pathForResource:@"game" ofType:@"json"];
        std::ifstream f(gj ? gj.fileSystemRepresentation : "");
        std::string text((std::istreambuf_iterator<char>(f)), {});
        if (!ParseGameConfig(text, _w.game, error)) {
            NSAlert* a = [[NSAlert alloc] init];
            a.messageText = @"The launcher is missing its game file.";
            a.informativeText = NS(error);
            [a runModal];
            [NSApp terminate:nil];
            return;
        }
    }
    _w.own_version = Str([bundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"]);
    _w.self = bundle.bundlePath.fileSystemRepresentation;
    _w.root = _w.self.parent_path() / _w.game.short_name;
    std::error_code ec;
    fs::create_directories(_w.root, ec);
    if (ec) {
        NSAlert* a = [[NSAlert alloc] init];
        a.messageText = @"The launcher cannot write beside itself.";
        a.informativeText = @"Move it into a folder of its own that you can write to, such as one in Documents, and open it again.";
        [a runModal];
        [NSApp terminate:nil];
        return;
    }
    _w.Log("launcher " + _w.own_version + " in " + U8(_w.self.parent_path()));
    // the feed: a file beside the launcher, else the one built in
    {
        NSString* built = [bundle pathForResource:NS(_w.game.short_name + "-updates") ofType:@"txt"];
        if (built) {
            std::ifstream f(built.fileSystemRepresentation);
            _w.feed_text.assign(std::istreambuf_iterator<char>(f), {});
        }
        std::string fe;
        if (LoadFeed(_w.self.parent_path() / (_w.game.short_name + "-updates.txt"), _w.feed, fe, _w.feed_text))
            _w.Log("update feed: " + _w.feed.url);
        else
            _w.Log("update feed: none" + (fe.empty() ? std::string() : ": " + fe));
    }
    _w.Load();
    // tests, with no one at the window: --test-disc <copy> chooses the game, --test-get-ready presses Get the game
    // ready, --test-dump prints what VoiceOver would find (each control's role and label, in Tab order), then quits
    NSArray<NSString*>* args = NSProcessInfo.processInfo.arguments;
    NSUInteger at = [args indexOfObject:@"--test-disc"];
    if (at != NSNotFound && at + 1 < args.count) {
        _w.copy = CheckGame(_w.game, args[at + 1].fileSystemRepresentation);
        _w.saved["disc"] = U8(_w.copy.path);
        _w.Log("test: your game: " + (_w.copy.ok ? _w.copy.release : _w.copy.error));
    }
    _test = [args containsObject:@"--test-get-ready"] ? 1 : [args containsObject:@"--test-dump"] ? 2
          : [args containsObject:@"--test-play"] ? 3 : [args containsObject:@"--test-update-launcher"] ? 4 : 0;
    __weak Launcher* weak = self;
    _w.changed = [weak] {
        dispatch_async(dispatch_get_main_queue(), ^{ [weak refresh]; });
    };
    [self makeWindow];
    [self makeMenu];
    [self startPad];

    // the start: the check for a new version (a setting), then the game started by itself when that is the choice and
    // nothing needs doing (Shift held: not this time)
    _autoPlay = _w.PlayAtStart() && _w.Built() && !(NSEvent.modifierFlags & NSEventModifierFlagShift);
    if (_w.CheckAtStart() || !_w.Installed()) {
        [self run:[self](std::string& e) { return _w.Check(e); } done:""];
    } else if (_autoPlay) {
        [self play:nil];
    }
    [self refresh];
    if (_test == 2) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            [self dump];
            [NSApp terminate:nil];
        });
    }
}

- (void)dump {
    for (NSTabViewItem* item in _tabs.tabViewItems) {
        [_tabs selectTabViewItem:item];
        [_window recalculateKeyViewLoop];
        std::printf("== tab %s\n", Str(item.label).c_str());
        // as VoiceOver finds it: the accessibility children, from the window down
        std::function<void(id, int)> walk = [&](id e, int depth) {
            if (depth > 30) return;
            NSString* role = [e respondsToSelector:@selector(accessibilityRole)] ? [e accessibilityRole] : nil;
            if ([e respondsToSelector:@selector(isAccessibilityHidden)] && [e isAccessibilityHidden]) return;
            NSString* label = [e accessibilityLabel];
            if (!label.length && [e respondsToSelector:@selector(accessibilityTitle)]) label = [e accessibilityTitle];
            if (!label.length && [e respondsToSelector:@selector(accessibilityValue)]) {
                id v = [e accessibilityValue];
                if ([v isKindOfClass:NSString.class]) label = v;
            }
            bool interesting = role && ![role isEqual:NSAccessibilityGroupRole] && ![role isEqual:NSAccessibilityScrollAreaRole] &&
                               ![role isEqual:NSAccessibilityScrollBarRole] && ![role isEqual:NSAccessibilitySplitGroupRole];
            if (interesting) {
                id value = [e respondsToSelector:@selector(accessibilityValue)] ? [e accessibilityValue] : nil;
                bool enabled = [e respondsToSelector:@selector(isAccessibilityEnabled)] ? [e isAccessibilityEnabled] : true;
                std::printf("  %s%s%s: %s\n", Str(role).c_str(), enabled ? "" : " (dimmed)",
                            [value isKindOfClass:NSNumber.class] && [role isEqual:NSAccessibilityCheckBoxRole] ? ([value boolValue] ? " checked" : " unchecked") : "",
                            Str(label).substr(0, 120).c_str());
            }
            for (id c in [e accessibilityChildren]) walk(c, depth + 1);
        };
        walk(item.view, 0);
        std::printf("  -- Tab order:");
        NSView* k = _tabs;
        for (int i = 0; i < 40; i++) {
            k = k.nextValidKeyView;
            if (!k || k == _tabs) break;
            std::printf(" [%s]", [k isKindOfClass:NSButton.class] ? Str(((NSButton*)k).title).c_str() : Str(NSStringFromClass(k.class)).c_str());
        }
        std::printf("\n");
    }
    std::fflush(stdout);
}

- (void)makeMenu {
    NSMenu* bar = [[NSMenu alloc] init];
    NSMenuItem* appItem = [[NSMenuItem alloc] init];
    [bar addItem:appItem];
    NSMenu* appMenu = [[NSMenu alloc] init];
    [appMenu addItemWithTitle:[NSString stringWithFormat:@"Quit %@", NS(_w.game.title + " Launcher")] action:@selector(terminate:) keyEquivalent:@"q"];
    appItem.submenu = appMenu;
    NSApp.mainMenu = bar;
}

- (void)makeWindow {
    _window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 720, 600)
                                          styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                            backing:NSBackingStoreBuffered
                                              defer:NO];
    _window.title = NS(_w.game.title + " Launcher");
    _window.delegate = self;
    _window.minSize = NSMakeSize(560, 460);
    _window.autorecalculatesKeyViewLoop = YES;

    // Game
    _newHead = Head(@"A new version");
    _newText = Text(@"");
    _updateLauncher = [self button:@"Update the launcher" action:@selector(updateLauncher:)];
    _whatsNew = [self button:@"What's new" action:@selector(whatsNew:)];
    _later = [self button:@"Later" action:@selector(later:)];
    _gameText = Text(@"");
    _choose = [self button:@"Choose your game..." action:@selector(choose:)];
    _readyHead = Head(@"Getting the game ready");
    _readyText = Text(@"");
    _getReady = [self button:@"Get the game ready" action:@selector(getReady:)];
    _getReady.keyEquivalent = @"\r";
    _play = [self button:@"Play" action:@selector(play:)];
    _play.font = [NSFont boldSystemFontOfSize:15];
    _playAtStart = [self check:@"Start the game when the launcher opens, if nothing needs updating" action:@selector(playAtStart:)];
    _checkAtStart = [self check:@"Look for a new version when the launcher opens" action:@selector(checkAtStart:)];
    _lookNow = [self button:@"Look now" action:@selector(lookNow:)];
    _playNote = Text(@"In the game, F1 opens the PC settings. Saves, settings and logs stay in the game's folder.");
    _playNote.textColor = NSColor.secondaryLabelColor;
    _gameStack = Column(@[
        _newHead, _newText, Row(@[ _updateLauncher, _whatsNew, _later ]), Head(@"Your game"), _gameText, _choose, _readyHead,
        _readyText, _getReady, Head(@"Play"), _play, _playAtStart, _checkAtStart, _lookNow, _playNote
    ]);
    [_gameStack setCustomSpacing:20 afterView:_choose];
    [_gameStack setCustomSpacing:20 afterView:_getReady];

    // Manage
    _installText = Text(@"");
    _openGame = [self button:@"Open the game's folder" action:@selector(openGame:)];
    _openLog = [self button:@"Open launcher.log" action:@selector(openLog:)];
    _openBackups = [self button:@"Open the backups folder" action:@selector(openBackups:)];
    _spaceText = Text(@"");
    _removeBuild = [self button:@"Remove the build's files" action:@selector(removeBuild:)];
    _buildAgain = [self button:@"Build the game's code again" action:@selector(buildAgain:)];
    NSStackView* manage = Column(@[
        Head(@"This install"), _installText, Head(@"Folders"), _openGame, _openLog, _openBackups, Head(@"Space and repairs"),
        _spaceText, _removeBuild, _buildAgain
    ]);

    // Log
    NSScrollView* logScroll = [NSTextView scrollableTextView];
    _logView = logScroll.documentView;
    _logView.editable = NO;
    _logView.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
    _logView.accessibilityLabel = @"The launcher's log";

    _tabs = [[NSTabView alloc] init];
    _tabs.delegate = self;
    NSTabViewItem* item;
    item = [[NSTabViewItem alloc] initWithIdentifier:@"game"];
    item.label = @"Game";
    item.view = Scrolled(_gameStack);
    [_tabs addTabViewItem:item];
    item = [[NSTabViewItem alloc] initWithIdentifier:@"manage"];
    item.label = @"Manage";
    item.view = Scrolled(manage);
    [_tabs addTabViewItem:item];
    item = [[NSTabViewItem alloc] initWithIdentifier:@"log"];
    item.label = @"Log";
    item.view = logScroll;
    [_tabs addTabViewItem:item];

    // the footer: what is going on
    _statusText = [NSTextField labelWithString:@""];
    _statusText.lineBreakMode = NSLineBreakByTruncatingTail;
    _bar = [[NSProgressIndicator alloc] init];
    _bar.indeterminate = NO;
    _bar.minValue = 0;
    _bar.maxValue = 1;
    _bar.accessibilityLabel = @"Progress";
    _stop = [self button:@"Stop" action:@selector(stop:)];
    NSStackView* footer = Row(@[ _statusText, _bar, _stop ]);
    footer.edgeInsets = NSEdgeInsetsMake(6, 20, 10, 20);
    footer.detachesHiddenViews = YES;
    [_bar.widthAnchor constraintEqualToConstant:160].active = YES;
    [_statusText setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    NSStackView* all = [NSStackView stackViewWithViews:@[ _tabs, footer ]];
    all.orientation = NSUserInterfaceLayoutOrientationVertical;
    all.spacing = 0;
    all.edgeInsets = NSEdgeInsetsMake(10, 10, 0, 10);
    [footer.widthAnchor constraintEqualToAnchor:all.widthAnchor].active = YES;
    _window.contentView = all;
    [_window center];
    [_window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

// VoiceOver says text without moving its cursor (progress, outcomes)
- (void)announce:(const std::string&)text {
    if (text.empty()) return;
    NSAccessibilityPostNotificationWithUserInfo(NSApp, NSAccessibilityAnnouncementRequestedNotification, @{
        NSAccessibilityAnnouncementKey : NS(text),
        NSAccessibilityPriorityKey : @(NSAccessibilityPriorityHigh)
    });
}

- (void)refresh {
    Status st;
    std::string error, done;
    std::deque<std::string> log;
    {
        std::lock_guard l(_w.lock);
        st = _w.status;
        error = _w.error;
        done = _w.done;
        if (_w.log.size() != _logShown) log = _w.log;
    }
    const bool busy = _w.busy;
    const bool installed = _w.Installed(), built = _w.Built();

    // a new launcher
    const bool offer = _w.launcher_update && !_w.later;
    _newHead.hidden = _newText.hidden = _updateLauncher.hidden = _whatsNew.hidden = _later.hidden = !offer;
    _updateLauncher.superview.hidden = !offer;
    if (offer) _newText.stringValue = NS("Launcher version " + _w.feed.version + " is out. Update the launcher; your saves and settings are kept.");

    // your game
    if (_w.copy.ok)
        _gameText.stringValue = NS("Your game: " + U8(_w.copy.path.filename()) + " (" + _w.copy.release + ", " +
                                   (_w.copy.iso ? "a disc image" : "a folder of the disc's files") + ").");
    else
        _gameText.stringValue = NS("Choose your disc image (.iso) or the folder with the disc's files. It must be the " +
                                   _w.game.title + " release this supports: " +
                                   (_w.game.releases.empty() ? std::string("") : _w.game.releases.begin()->second) + ".");
    _choose.title = _w.copy.ok ? @"Choose another copy..." : @"Choose your game...";
    _choose.enabled = !busy;

    // getting ready
    const bool update = installed && _w.game_update;
    _readyHead.stringValue = built && !update ? @"Ready to play" : @"Getting the game ready";
    std::string ready;
    if (!_w.copy.ok) ready = "Once your game is chosen, the launcher downloads the game (no game code), then this Mac builds the game's code from your disc, in about half a minute.";
    else if (update) ready = "Version " + _w.feed.version + " of the game is ready to install (yours: " + _w.saved.value("version", std::string("an earlier one")) + "). Your saves and settings are backed up first and kept.";
    else if (built) ready = "Version " + _w.saved.value("version", std::string("?")) + " is installed and built from your disc.";
    else if (installed) ready = "The game is downloaded. Its code is built from your disc next.";
    else ready = "The launcher downloads the game (no game code), then this Mac builds the game's code from your disc, in about half a minute. You can stop at any time; it carries on where it left off.";
    _readyText.stringValue = NS(ready);
    _getReady.hidden = built && !update;
    _getReady.title = update ? @"Update" : @"Get the game ready";
    _getReady.enabled = !busy && _w.copy.ok;
    _play.enabled = built && !busy;
    _playAtStart.state = _w.PlayAtStart() ? NSControlStateValueOn : NSControlStateValueOff;
    _checkAtStart.state = _w.CheckAtStart() ? NSControlStateValueOn : NSControlStateValueOff;
    _lookNow.enabled = !busy && _w.feed.ok;

    // manage
    std::string install = installed ? "Version " + _w.saved.value("version", std::string("?")) + " in " + U8(_w.Play()) + "." : "The game is not installed yet.";
    install += " Launcher " + _w.own_version + ".";
    if (_w.copy.ok) install += " Your game: " + U8(_w.copy.path) + ".";
    _installText.stringValue = NS(install);
    const uint64_t build_bytes = _w.BuildFilesBytes();
    _spaceText.stringValue = NS(build_bytes ? "The build's own files take " + Megabytes(build_bytes) +
                                                  ". Removing them frees that space; the game still starts, and the next update builds its code from the start (half a minute more)."
                                            : "Nothing to free: the build's files are already gone.");
    _removeBuild.enabled = build_bytes && !busy;
    _buildAgain.enabled = installed && _w.copy.ok && !busy;
    _openGame.enabled = installed;
    _openBackups.enabled = fs::exists(_w.root / "backups");

    // the log
    if (!log.empty()) {
        std::string text;
        for (const std::string& l : log) text += l + "\n";
        _logView.string = NS(text);
        [_logView scrollToEndOfDocument:nil];
        _logShown = log.size();
    }

    // the footer
    std::string line = busy ? st.step + (st.detail.empty() ? "" : ", " + st.detail) : !error.empty() ? error : done;
    if (!busy && line.empty()) line = built && !update ? "Ready to play." : "";
    _statusText.stringValue = NS(line);
    _statusText.textColor = !busy && !error.empty() ? NSColor.systemRedColor : NSColor.labelColor;
    _bar.hidden = !busy || st.fraction < 0;
    _bar.doubleValue = st.fraction < 0 ? 0 : st.fraction;
    _stop.hidden = !busy;

    // said aloud: each step, each quarter of a long one, and how it ended
    if (busy) {
        if (st.step != _saidStep && !st.step.empty()) {
            _saidStep = st.step;
            _saidQuarter = 0;
            [self announce:st.step];
        } else if (st.fraction >= 0 && int(st.fraction * 4) > _saidQuarter && st.fraction < 1) {
            _saidQuarter = int(st.fraction * 4);
            [self announce:std::to_string(_saidQuarter * 25) + " percent"];
        }
        _saidOutcome.clear();
    } else {
        _saidStep.clear();
        std::string outcome = !error.empty() ? error : done;
        if (outcome != _saidOutcome) {
            _saidOutcome = outcome;
            [self announce:outcome];
        }
    }
    [_window recalculateKeyViewLoop];
}

// the work's end: what comes next (the start's check, then Play by itself)
- (void)finished {
    if (_test == 1 && !_w.busy) {
        if ((_w.Built() && !_w.game_update) || !_w.error.empty() || _w.copy.ok == false) {
            std::printf("test: %s\n", _w.Built() ? "ready" : _w.error.c_str());
            [NSApp terminate:nil];
        } else {
            [self getReady:nil];
        }
        return;
    }
    if (_test == 3 && !_w.busy) {
        _test = 0;
        [self play:nil];
        return;
    }
    if (_test == 4 && !_w.busy) {
        _test = 0;
        std::printf("test: launcher update offered: %s\n", _w.launcher_update ? "yes" : "no");
        if (_w.launcher_update) [self updateLauncher:nil];
        else [NSApp terminate:nil];
        return;
    }
    if (_autoPlay && !_w.busy) {
        if (_w.Built() && !_w.game_update && !_w.launcher_update) [self play:nil];
        _autoPlay = false;
    }
}

// --- actions

- (void)run:(std::function<bool(std::string&)>)job done:(std::string)done {
    __weak Launcher* weak = self;
    _w.Start(
        [job, weak](std::string& e) {
            bool ok = job(e);
            dispatch_async(dispatch_get_main_queue(), ^{ [weak finished]; });
            return ok;
        },
        done);
}

- (void)choose:(id)sender {
    NSOpenPanel* p = [NSOpenPanel openPanel];
    p.canChooseFiles = YES;
    p.canChooseDirectories = YES;
    p.allowsMultipleSelection = NO;
    p.message = NS("Choose your " + _w.game.title + " disc image (.iso), or the folder with the disc's files");
    p.prompt = @"Choose";
    [p beginSheetModalForWindow:_window
              completionHandler:^(NSModalResponse r) {
                  if (r != NSModalResponseOK) return;
                  const fs::path path = p.URL.fileSystemRepresentation;
                  GameCheck c = CheckGame(_w.game, path);
                  if (!c.ok) {
                      _w.Log("your game: " + U8(path) + ": " + c.error);
                      NSAlert* a = [[NSAlert alloc] init];
                      a.messageText = @"That is not a copy this launcher can use.";
                      a.informativeText = NS(c.error);
                      [a beginSheetModalForWindow:_window completionHandler:nil];
                      return;
                  }
                  _w.copy = c;
                  _w.saved["disc"] = U8(c.path);
                  _w.Save();
                  _w.Log("your game: " + U8(c.path) + " (" + c.release + ", sha1 " + c.sha1 + ")");
                  [self announce:"Your game: " + c.release + ". It is the right copy."];
                  if (_w.Installed()) {
                      std::string e;
                      _w.PlaceGame(e);
                      if (!e.empty()) _w.Log(e);
                  }
                  [self refresh];
              }];
}

- (void)getReady:(id)sender {
    [self run:[self](std::string& e) { return _w.GetReady(e); } done:"The game is ready. Press Play."];
}

- (void)play:(id)sender {
    if (!_w.Built() || _game) return;
    _w.Log("starting the game");
    NSWorkspaceOpenConfiguration* c = [NSWorkspaceOpenConfiguration configuration];
    c.environment = @{@"FN2_NO_UPDATE_CHECK" : @"1"};  // the launcher looks for updates, not the game
    c.createsNewApplicationInstance = YES;
    NSURL* url = [NSURL fileURLWithPath:NS(U8(_w.App()))];
    [NSWorkspace.sharedWorkspace openApplicationAtURL:url
                                        configuration:c
                                    completionHandler:^(NSRunningApplication* app, NSError* err) {
                                        dispatch_async(dispatch_get_main_queue(), ^{
                                            if (!app) {
                                                _w.Log("the game did not start: " + Str(err.localizedDescription));
                                                [self announce:"The game did not start."];
                                                return;
                                            }
                                            // out of the way until the game ends
                                            _game = app;
                                            [NSWorkspace.sharedWorkspace.notificationCenter addObserver:self selector:@selector(ended:)
                                                                                                   name:NSWorkspaceDidTerminateApplicationNotification object:nil];
                                            if (app.terminated) [self ended:nil];
                                            else [NSApp hide:nil];
                                        });
                                    }];
}
- (void)ended:(NSNotification*)note {
    NSRunningApplication* app = note.userInfo[NSWorkspaceApplicationKey];
    if (!_game || (note && app.processIdentifier != _game.processIdentifier)) return;
    [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:self name:NSWorkspaceDidTerminateApplicationNotification object:nil];
    _game = nil;
    _w.Log("the game ended");
    if (getenv("FN2_LAUNCHER_TEST_QUIT")) [NSApp terminate:nil];
    [NSApp unhide:nil];
    [NSApp activateIgnoringOtherApps:YES];
    [_window makeKeyAndOrderFront:nil];
}

- (void)playAtStart:(NSButton*)sender {
    _w.saved["play_at_start"] = sender.state == NSControlStateValueOn;
    _w.Save();
}
- (void)checkAtStart:(NSButton*)sender {
    _w.saved["check_updates"] = sender.state == NSControlStateValueOn;
    _w.Save();
}
- (void)lookNow:(id)sender {
    __weak Launcher* weak = self;
    [self run:[self](std::string& e) {
        if (!_w.Check(e)) return false;
        std::lock_guard l(_w.lock);
        _w.done = _w.game_update || _w.launcher_update ? "Version " + _w.feed.version + " is out." : "You have the latest version.";
        return true;
    } done:""];
    (void)weak;
}
- (void)updateLauncher:(id)sender {
    [self run:[self](std::string& e) { return _w.UpdateSelf(e); } done:""];
}
- (void)whatsNew:(id)sender {
    NSAlert* a = [[NSAlert alloc] init];
    a.messageText = NS("What's new in " + _w.feed.version);
    a.informativeText = NS(_w.feed.notes.empty() ? std::string("No notes came with this version.") : _w.feed.notes);
    [a beginSheetModalForWindow:_window completionHandler:nil];
}
- (void)later:(id)sender {
    _w.later = true;
    [self refresh];
    [_window makeFirstResponder:_choose];
}
- (void)stop:(id)sender {
    _w.cancel = true;
}
- (void)openGame:(id)sender {
    [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:NS(U8(_w.Play()))]];
}
- (void)openLog:(id)sender {
    [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:NS(U8(_w.root / "launcher.log"))]];
}
- (void)openBackups:(id)sender {
    [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:NS(U8(_w.root / "backups"))]];
}
- (void)removeBuild:(id)sender {
    [self run:[self](std::string& e) { return _w.RemoveBuildFiles(e); } done:"The build's files are removed."];
}
- (void)buildAgain:(id)sender {
    [self run:[self](std::string& e) { return _w.BuildAgain(e); } done:"The game's code is built again. Press Play."];
}

- (void)tabView:(NSTabView*)tabView didSelectTabViewItem:(NSTabViewItem*)item {
    [_window recalculateKeyViewLoop];
}
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)app {
    return YES;
}
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)app {
    _w.cancel = true;
    if (_w.worker.joinable()) _w.worker.join();
    return NSTerminateNow;
}

// --- the controller: read 60 times a second while the launcher is in front (the game reads its own once it runs)

enum : uint32_t { kUp = 1, kDown = 2, kLeft = 4, kRight = 8, kA = 16, kB = 32, kLB = 64, kRB = 128 };

- (void)startPad {
    _pad = [NSTimer scheduledTimerWithTimeInterval:1.0 / 60 target:self selector:@selector(readPad:) userInfo:nil repeats:YES];
}
- (void)readPad:(NSTimer*)t {
    if (!NSApp.active || _game) {
        _held = 0;
        return;
    }
    uint32_t now = 0;
    for (GCController* c in GCController.controllers) {
        GCExtendedGamepad* g = c.extendedGamepad;
        if (!g) continue;
        if (g.dpad.up.pressed || g.leftThumbstick.yAxis.value > 0.6f) now |= kUp;
        if (g.dpad.down.pressed || g.leftThumbstick.yAxis.value < -0.6f) now |= kDown;
        if (g.dpad.left.pressed || g.leftThumbstick.xAxis.value < -0.6f) now |= kLeft;
        if (g.dpad.right.pressed || g.leftThumbstick.xAxis.value > 0.6f) now |= kRight;
        if (g.buttonA.pressed) now |= kA;
        if (g.buttonB.pressed) now |= kB;
        if (g.leftShoulder.pressed) now |= kLB;
        if (g.rightShoulder.pressed) now |= kRB;
    }
    const double clock = NSProcessInfo.processInfo.systemUptime;
    uint32_t pressed = now & ~_held;
    // held directions repeat, as a key does
    const uint32_t dirs = now & (kUp | kDown | kLeft | kRight);
    if (dirs && (_held & dirs) == dirs && clock >= _repeatAt) {
        pressed |= dirs;
        _repeatAt = clock + 0.12;
    } else if (pressed & (kUp | kDown | kLeft | kRight)) {
        _repeatAt = clock + 0.45;
    }
    _held = now;
    if (!pressed) return;
    NSWindow* w = NSApp.keyWindow ?: _window;
    // a sheet or an alert in front: A presses its default button, B its cancel
    if (w.attachedSheet) w = w.attachedSheet;
    NSResponder* f = w.firstResponder;
    if (pressed & kDown || pressed & kRight) {
        if ((pressed & kRight) && f == _tabs) [_tabs selectNextTabViewItem:nil];
        else if (pressed & kDown) [w selectNextKeyView:nil];
    }
    if (pressed & kUp || pressed & kLeft) {
        if ((pressed & kLeft) && f == _tabs) [_tabs selectPreviousTabViewItem:nil];
        else if (pressed & kUp) [w selectPreviousKeyView:nil];
    }
    if (pressed & kLB) {
        [_tabs selectPreviousTabViewItem:nil];
        [_window makeFirstResponder:_tabs];
    }
    if (pressed & kRB) {
        [_tabs selectNextTabViewItem:nil];
        [_window makeFirstResponder:_tabs];
    }
    if (pressed & kA) {
        if ([f isKindOfClass:NSButton.class]) [(NSButton*)f performClick:nil];
        else [w.contentView.window keyDown:[NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:w.windowNumber context:nil characters:@"\r" charactersIgnoringModifiers:@"\r" isARepeat:NO keyCode:36]];
    }
    if (pressed & kB) {
        if (w != _window) [w.sheetParent endSheet:w returnCode:NSModalResponseCancel];
        else [_window makeFirstResponder:_tabs];
    }
}

@end

int main(int argc, const char* argv[]) {
    @autoreleasepool {
        NSApplication* app = NSApplication.sharedApplication;
        app.activationPolicy = NSApplicationActivationPolicyRegular;
        Launcher* delegate = [[Launcher alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
