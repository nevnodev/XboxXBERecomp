// speech::Say on macOS: VoiceOver's announcements while it runs, so the user's voice, rate and verbosity apply; else,
// with XBE_SPEECH=1, the system voice (tests and people without VoiceOver)
#import <AppKit/AppKit.h>
#import <AVFoundation/AVFoundation.h>

#include <cstdlib>
#include <string>

#include "core/speech.h"

namespace speech {

namespace {
bool Forced() {
    static const bool on = [] {
        const char* e = std::getenv("XBE_SPEECH");
        return e && *e == '1';
    }();
    return on;
}
}  // namespace

bool Active() {
    if (Forced()) return true;
    @autoreleasepool {
        return [[NSWorkspace sharedWorkspace] isVoiceOverEnabled];
    }
}

void Say(const std::string& text) {
    if (text.empty()) return;
    NSString* s = [NSString stringWithUTF8String:text.c_str()];
    if (!s) return;
    // AppKit wants the main thread: the window's own (the SDL host's event loop)
    dispatch_async(dispatch_get_main_queue(), ^{
      if ([[NSWorkspace sharedWorkspace] isVoiceOverEnabled]) {
          id target = NSApp.mainWindow ? (id)NSApp.mainWindow : (id)NSApp;
          NSAccessibilityPostNotificationWithUserInfo(
              target, NSAccessibilityAnnouncementRequestedNotification,
              @{NSAccessibilityAnnouncementKey : s, NSAccessibilityPriorityKey : @(NSAccessibilityPriorityHigh)});
      } else if (Forced()) {
          static AVSpeechSynthesizer* voice = [[AVSpeechSynthesizer alloc] init];
          [voice stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
          [voice speakUtterance:[AVSpeechUtterance speechUtteranceWithString:s]];
      }
    });
}

}  // namespace speech
