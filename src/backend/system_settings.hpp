#pragma once

#include <string>

namespace tashdeb {

// The file that keeps the language: %APPDATA%\tashdeb\language.txt on Windows,
// ~/.local/share/tashdeb/language.txt on Linux. UTF-8. Empty if there is no such place.
[[nodiscard]] std::string language_setting();
// Makes the folder for it. False if that is not possible.
[[nodiscard]] bool make_settings_folder();

}  // namespace tashdeb
