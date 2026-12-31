#pragma once

#include <string>

namespace tashdeb {

// The file that keeps the language: %APPDATA%\tashdeb\language.txt on Windows,
// ~/.local/share/tashdeb/language.txt on Linux. UTF-8. Empty if there is no such place.
[[nodiscard]] std::string language_setting();
// Makes the folder for it. False if that is not possible.
[[nodiscard]] bool make_settings_folder();

// Gives memory back to the system that was freed but is still held for later, for example
// after a large folder was shown. Takes a few milliseconds, so call it when nothing moves.
void release_unused_memory();
// Lets Windows use the memory for others that Tashdeb needed only to start or to draw. It
// comes back by itself, page by page, when it is touched. Only for a longer rest.
void hand_back_memory();

}  // namespace tashdeb
