#include <cwchar>
#include <windows.h>

// Keep diagnostics in the console executable while a normal desktop launch
// creates the native interface without an extra console window.
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    wchar_t path[32768]{};
    if (!GetModuleFileNameW(nullptr, path, 32768))
        return 1;
    wchar_t* slash = wcsrchr(path, L'\\');
    if (!slash)
        return 1;
    slash[1] = 0;
    SetEnvironmentVariableW(L"GST_PLUGIN_PATH_1_0", L"");
    wchar_t plugins[32768]{}, scanner[32768]{}, search[32768]{}, existing[24000]{};
    swprintf_s(plugins, 32768, L"%lslib\\gstreamer-1.0", path);
    swprintf_s(scanner, 32768, L"%lslibexec\\gstreamer-1.0\\gst-plugin-scanner.exe", path);
    GetEnvironmentVariableW(L"PATH", existing, 24000);
    swprintf_s(search, 32768, L"%ls;%ls", path, existing);
    SetEnvironmentVariableW(L"PATH", search);
    SetEnvironmentVariableW(L"GST_PLUGIN_SYSTEM_PATH_1_0", plugins);
    SetEnvironmentVariableW(L"GST_PLUGIN_SCANNER", scanner);
    wchar_t executable[32768];
    swprintf_s(executable, 32768, L"%lslantern.exe", path);
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable, nullptr, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        path, &startup, &process)) {
        MessageBoxW(
            nullptr,
            L"Cannot start lantern.exe. Keep the application and its runtime files together.",
            L"Lantern", MB_OK | MB_ICONERROR);
        return 1;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return 0;
}
