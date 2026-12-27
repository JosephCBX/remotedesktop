#include "windows_update.hpp"
#include <array>
#include <charconv>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <windows.h>
#include <winhttp.h>

namespace lantern {
namespace {
using InternetHandle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;

std::optional<std::array<unsigned, 3>> parse_version(std::string_view value) {
    std::array<unsigned, 3> numbers{};
    for (size_t index = 0; index < numbers.size(); ++index) {
        const auto separator = value.find('.');
        const auto part = value.substr(0, separator);
        if ((separator == value.npos) != (index == numbers.size() - 1) ||
            part.empty() || (part.size() > 1 && part.front() == '0'))
            return {};
        const auto end = part.data() + part.size();
        const auto parsed = std::from_chars(part.data(), end, numbers[index]);
        if (parsed.ec != std::errc{} || parsed.ptr != end || numbers[index] > 65535)
            return {};
        if (separator != value.npos)
            value.remove_prefix(separator + 1);
    }
    return numbers;
}

std::string fetch_release_version() {
    const auto failed = "Could not reach the Lantern update feed.";
    const InternetHandle session(
        WinHttpOpen(L"Lantern/" LANTERN_VERSION, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0),
        WinHttpCloseHandle);
    if (!session || !WinHttpSetTimeouts(session.get(), 3000, 3000, 3000, 3000))
        throw std::runtime_error(failed);
    const InternetHandle connection(
        WinHttpConnect(session.get(), L"github.com", INTERNET_DEFAULT_HTTPS_PORT, 0),
        WinHttpCloseHandle);
    if (!connection)
        throw std::runtime_error(failed);
    const InternetHandle request(
        WinHttpOpenRequest(connection.get(), L"GET",
                           L"/" LANTERN_WINDOWS_RELEASE_REPO
                           L"/releases/latest/download/lantern-windows-version.txt",
                           nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                           WINHTTP_FLAG_SECURE),
        WinHttpCloseHandle);
    DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    DWORD autologon = WINHTTP_AUTOLOGON_SECURITY_LEVEL_HIGH;
    if (!request ||
        !WinHttpSetOption(request.get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof(redirects)) ||
        !WinHttpSetOption(request.get(), WINHTTP_OPTION_AUTOLOGON_POLICY, &autologon, sizeof(autologon)) ||
        !WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA,
                            0, 0, 0) ||
        !WinHttpReceiveResponse(request.get(), nullptr))
        throw std::runtime_error(failed);
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX))
        throw std::runtime_error(failed);
    if (status == 404)
        throw std::runtime_error("No public Windows update is published yet.");
    if (status != 200)
        throw std::runtime_error(failed);
    char buffer[64];
    std::string version;
    for (DWORD count = 0;;) {
        if (!WinHttpReadData(request.get(), buffer, sizeof(buffer), &count))
            throw std::runtime_error(failed);
        if (!count)
            break;
        version.append(buffer, count);
        if (version.size() > sizeof(buffer))
            throw std::runtime_error("The Windows update version is invalid.");
    }
    const auto end = version.find_last_not_of(" \t\r\n");
    version.resize(end == version.npos ? 0 : end + 1);
    return version;
}
} // namespace

std::optional<std::string> check_windows_update() {
    auto version = fetch_release_version();
    const auto latest = parse_version(version);
    if (!latest)
        throw std::runtime_error("The Windows update version is invalid.");
    if (const auto current = parse_version(LANTERN_VERSION); current && *latest > *current)
        return version;
    return {};
}

std::wstring windows_update_download(const std::string& version) {
    if (!parse_version(version))
        throw std::runtime_error("The Windows update version is invalid.");
    return L"https://github.com/" LANTERN_WINDOWS_RELEASE_REPO L"/releases/download/v" +
           std::wstring(version.begin(), version.end()) + L"/Lantern-Windows-x64-Setup.exe";
}
} // namespace lantern
