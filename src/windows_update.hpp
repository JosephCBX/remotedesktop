#pragma once

#include <optional>
#include <string>

namespace lantern {
// An empty result means the feed is valid and the installed version is current.
std::optional<std::string> check_windows_update();
std::wstring windows_update_download(const std::string& version);
} // namespace lantern
