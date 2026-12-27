#include "lantern/preferences.hpp"
#include <stdexcept>
#ifdef _WIN32
// clang-format off
#include <windows.h>
#include <wincred.h>
// clang-format on
#elif defined(__APPLE__)
#include <Security/Security.h>
#endif

namespace lantern {
#ifdef _WIN32
static std::wstring target(const std::string& name) {
    return L"Lantern/" + std::wstring(name.begin(), name.end());
}
std::optional<std::string> read_secret(const std::string& name) {
    PCREDENTIALW item = nullptr;
    if (!CredReadW(target(name).c_str(), CRED_TYPE_GENERIC, 0, &item)) {
        if (GetLastError() == ERROR_NOT_FOUND)
            return {};
        throw std::runtime_error("Lantern could not open Windows Credential Manager.");
    }
    std::string value(reinterpret_cast<const char*>(item->CredentialBlob),
                      item->CredentialBlobSize);
    CredFree(item);
    return value;
}
void save_secret(const std::string& name, const std::string& value) {
    auto key = target(name);
    CREDENTIALW item{};
    item.Type = CRED_TYPE_GENERIC;
    item.TargetName = key.data();
    item.CredentialBlobSize = DWORD(value.size());
    item.CredentialBlob = reinterpret_cast<BYTE*>(const_cast<char*>(value.data()));
    item.Persist = CRED_PERSIST_LOCAL_MACHINE;
    if (!CredWriteW(&item, 0))
        throw std::runtime_error("Windows Credential Manager could not save the Lantern pairing.");
}
void forget_secret(const std::string& name) {
    if (!CredDeleteW(target(name).c_str(), CRED_TYPE_GENERIC, 0) &&
        GetLastError() != ERROR_NOT_FOUND)
        throw std::runtime_error(
            "Windows Credential Manager could not remove the Lantern pairing.");
}
std::vector<std::pair<std::string, std::string>> list_secrets(const std::string& prefix) {
    const auto filter = target(prefix) + L"*";
    DWORD count = 0;
    PCREDENTIALW* items = nullptr;
    if (!CredEnumerateW(filter.c_str(), 0, &count, &items)) {
        if (GetLastError() == ERROR_NOT_FOUND)
            return {};
        throw std::runtime_error("Windows Credential Manager could not list saved devices.");
    }
    std::vector<std::pair<std::string, std::string>> result;
    try {
        for (DWORD i = 0; i < count; ++i) {
            const auto& item = *items[i];
            const std::wstring key(item.TargetName);
            const auto prefix_length = filter.size() - 1;
            if (item.Type != CRED_TYPE_GENERIC || key.size() <= prefix_length ||
                key.compare(0, prefix_length, filter, 0, prefix_length) != 0 ||
                !item.CredentialBlobSize)
                continue;
            const auto suffix = key.substr(prefix_length);
            result.emplace_back(std::string(suffix.begin(), suffix.end()),
                                std::string(reinterpret_cast<const char*>(item.CredentialBlob),
                                            item.CredentialBlobSize));
        }
    } catch (...) {
        CredFree(items);
        throw;
    }
    CredFree(items);
    return result;
}
#elif defined(__APPLE__)
static constexpr auto service = "dev.lantern.stream";
std::optional<std::string> read_secret(const std::string& name) {
    void* bytes = nullptr;
    UInt32 size = 0;
    auto status =
        SecKeychainFindGenericPassword(nullptr, sizeof("dev.lantern.stream") - 1, service,
                                       UInt32(name.size()), name.data(), &size, &bytes, nullptr);
    if (status == errSecItemNotFound)
        return {};
    if (status != errSecSuccess)
        throw std::runtime_error("Lantern could not read the pairing from your Mac Keychain.");
    std::string value(static_cast<const char*>(bytes), size);
    SecKeychainItemFreeContent(nullptr, bytes);
    return value;
}
void save_secret(const std::string& name, const std::string& value) {
    SecKeychainItemRef item = nullptr;
    auto status =
        SecKeychainFindGenericPassword(nullptr, sizeof("dev.lantern.stream") - 1, service,
                                       UInt32(name.size()), name.data(), nullptr, nullptr, &item);
    if (status == errSecItemNotFound)
        status = SecKeychainAddGenericPassword(nullptr, sizeof("dev.lantern.stream") - 1, service,
                                               UInt32(name.size()), name.data(),
                                               UInt32(value.size()), value.data(), nullptr);
    else if (status == errSecSuccess) {
        status = SecKeychainItemModifyAttributesAndData(item, nullptr, UInt32(value.size()),
                                                        value.data());
        CFRelease(item);
    }
    if (status != errSecSuccess)
        throw std::runtime_error("Lantern could not save the pairing in your Mac Keychain.");
}
void forget_secret(const std::string& name) {
    SecKeychainItemRef item = nullptr;
    auto status =
        SecKeychainFindGenericPassword(nullptr, sizeof("dev.lantern.stream") - 1, service,
                                       UInt32(name.size()), name.data(), nullptr, nullptr, &item);
    if (status == errSecItemNotFound)
        return;
    if (status == errSecSuccess) {
        status = SecKeychainItemDelete(item);
        CFRelease(item);
    }
    if (status != errSecSuccess)
        throw std::runtime_error("Lantern could not remove the pairing from your Mac Keychain.");
}
#else
std::optional<std::string> read_secret(const std::string&) {
    return {};
}
void save_secret(const std::string&, const std::string&) {
    throw std::runtime_error("Saved pairing requires Windows or macOS.");
}
void forget_secret(const std::string&) {
}
#endif
} // namespace lantern
