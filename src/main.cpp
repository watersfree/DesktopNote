#include "application.h"
#include "win_util.h"

#include <windows.h>
#include <commctrl.h>
#include <objbase.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iterator>
#include <string>

namespace {

wchar_t g_crash_log_path[MAX_PATH * 2]{};

void PrepareCrashLogPath() noexcept {
    try {
        const auto log_path = desktopnote::DesktopNoteDataRoot() / L"debug.log";
        std::error_code ignored;
        std::filesystem::create_directories(log_path.parent_path(), ignored);
        const std::wstring text = log_path.wstring();
        if (text.size() + 1 < std::size(g_crash_log_path)) {
            std::memcpy(g_crash_log_path, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
        }
    } catch (...) {
    }
}

LONG WINAPI LogUnhandledException(EXCEPTION_POINTERS* info) noexcept {
    if (g_crash_log_path[0] == L'\0' || !info || !info->ExceptionRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    const DWORD code = info->ExceptionRecord->ExceptionCode;
    const void* address = info->ExceptionRecord->ExceptionAddress;
    char module_name[MAX_PATH]{"unknown"};
    uintptr_t module_offset = 0;

    HMODULE module = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(address), &module) &&
        module) {
        char full_path[MAX_PATH]{};
        const DWORD len = GetModuleFileNameA(module, full_path, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            const char* slash = std::strrchr(full_path, '\\');
            const char* base = slash ? (slash + 1) : full_path;
            std::snprintf(module_name, sizeof(module_name), "%s", base);
        }
        module_offset = reinterpret_cast<uintptr_t>(address) - reinterpret_cast<uintptr_t>(module);
    }

    SYSTEMTIME st{};
    GetLocalTime(&st);
    char line[512]{};
    const int written = std::snprintf(
        line, sizeof(line),
        "[%04u-%02u-%02u %02u:%02u:%02u.%03u] FATAL unhandled exception code=0x%08lX addr=0x%llX module=%s+0x%llX\r\n",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
        static_cast<unsigned long>(code),
        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address)),
        module_name,
        static_cast<unsigned long long>(module_offset));
    if (written > 0) {
        HANDLE file = CreateFileW(g_crash_log_path, FILE_APPEND_DATA,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                  OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            DWORD bytes_written = 0;
            WriteFile(file, line, static_cast<DWORD>(written), &bytes_written, nullptr);
            FlushFileBuffers(file);
            CloseHandle(file);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

HWND WaitForExistingController(const std::wstring& instance_identifier) {
    constexpr ULONGLONG timeout_milliseconds = 5000;
    constexpr DWORD retry_milliseconds = 50;
    const ULONGLONG deadline = GetTickCount64() + timeout_milliseconds;
    do {
        if (HWND existing = FindWindowW(
                desktopnote::Application::kControllerClassName,
                instance_identifier.c_str())) {
            return existing;
        }
        Sleep(retry_milliseconds);
    } while (GetTickCount64() < deadline);
    return nullptr;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    PrepareCrashLogPath();
    SetUnhandledExceptionFilter(LogUnhandledException);
    desktopnote::LogDebug("=== DesktopNote starting ===");
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const HRESULT com_result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES};
    InitCommonControlsEx(&controls);

    const std::wstring mutex_name = desktopnote::DesktopNoteInstanceIdentifier();
    HANDLE mutex = CreateMutexW(nullptr, FALSE, mutex_name.c_str());
    if (!mutex) {
        desktopnote::LogDebug("CreateMutexW failed");
        if (SUCCEEDED(com_result)) CoUninitialize();
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        desktopnote::LogDebug("Second instance detected, finding controller window...");
        HWND existing = WaitForExistingController(mutex_name);
        if (existing) {
            DWORD existing_process = 0;
            GetWindowThreadProcessId(existing, &existing_process);
            if (existing_process != 0) AllowSetForegroundWindow(existing_process);
            desktopnote::LogDebug("Found existing controller window, posting show message");
            PostMessageW(existing, desktopnote::Application::kShowExistingInstance, 0, 0);
            CloseHandle(mutex);
            if (SUCCEEDED(com_result)) CoUninitialize();
            return 0;
        }
        desktopnote::LogDebug("Existing controller window not found; refusing to start a concurrent writer.");
        MessageBoxW(nullptr, L"DesktopNote 已在运行，但暂时无法响应。请稍后重试。",
                    L"DesktopNote", MB_OK | MB_ICONWARNING);
        CloseHandle(mutex);
        if (SUCCEEDED(com_result)) CoUninitialize();
        return 1;
    }

    int exit_code = 1;
    try {
        desktopnote::LogDebug("Creating Application object...");
        desktopnote::Application application(instance, mutex_name);
        desktopnote::LogDebug("Running Application.Run()...");
        exit_code = application.Run();
        desktopnote::LogDebug("Application.Run() returned with exit_code=" + std::to_string(exit_code));
    } catch (const std::exception& error) {
        desktopnote::LogDebug("Exception caught in wWinMain: " + std::string(error.what()));
        std::wstring message;
        try { message = desktopnote::Utf8ToWide(error.what()); }
        catch (...) { message = L"DesktopNote 启动失败"; }
        MessageBoxW(nullptr, message.c_str(), L"DesktopNote", MB_OK | MB_ICONERROR);
    } catch (...) {
        desktopnote::LogDebug("Unknown exception caught in wWinMain");
        MessageBoxW(nullptr, L"DesktopNote 发生未知严重错误", L"DesktopNote", MB_OK | MB_ICONERROR);
    }

    CloseHandle(mutex);
    if (SUCCEEDED(com_result)) CoUninitialize();
    return exit_code;
}
