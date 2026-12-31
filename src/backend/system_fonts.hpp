#pragma once

#include <string>
#include <vector>

namespace tashdeb {

// Font files that this system usually has, for letters that the built-in font lacks. The
// better choice comes first. Some may not exist. Paths are UTF-8.
[[nodiscard]] std::vector<std::string> system_font_files();

}  // namespace tashdeb
