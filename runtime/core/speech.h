#pragma once
#include <string>

// Speech for screen reader users, shared by the settings window and a game's own menu reading.
// Windows: the fn2access_Speak export of the fn2-access add-on's version.dll next to the exe when it is there, else
// NVDA through nvdaControllerClient64.dll next to the exe while NVDA runs; nothing otherwise (no system voice). macOS (the SDL host): VoiceOver's announcements while VoiceOver is on, so the user's own
// voice and rate speak; XBE_SPEECH=1 speaks with the system voice without VoiceOver (tests). Elsewhere: nothing.
namespace speech {

// says text (UTF-8) at once, cutting off what was being said
void Say(const std::string& text);
// a screen reader is there to speak (the add-on loaded, NVDA running, VoiceOver on)
bool Active();
// Windows: the fn2-access add-on's version.dll is loaded, reading the game's menus itself
bool AddOn();

}  // namespace speech
