#pragma once
#include <optional>
#include <string>

namespace lantern {
std::optional<std::string> read_secret(const std::string& name);
void save_secret(const std::string& name, const std::string& value);
void forget_secret(const std::string& name);
} // namespace lantern
