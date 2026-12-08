#pragma once
#include <string>

// Speech for screen reader users, shared by the settings window and a game's own menu reading.
// Windows: the fn2access_Speak export of a screen reader add-on's version.dll next to the exe (NVDA, else the Windows
// voice); nothing without one. macOS (the SDL host): VoiceOver's announcements while VoiceOver is on, so the user's own
// voice and rate speak; XBE_SPEECH=1 speaks with the system voice without VoiceOver (tests). Elsewhere: nothing.
namespace speech {

// says text (UTF-8) at once, cutting off what was being said
void Say(const std::string& text);
// a screen reader is there to speak (the add-on loaded, VoiceOver on)
bool Active();

}  // namespace speech
