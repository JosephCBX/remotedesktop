#pragma once
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace lantern {
std::optional<std::string> read_secret(const std::string& name);
void save_secret(const std::string& name, const std::string& value);
void forget_secret(const std::string& name);
#ifdef _WIN32
std::vector<std::pair<std::string, std::string>> list_secrets(const std::string& prefix);
#endif
} // namespace lantern
