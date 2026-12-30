// Step 29 - Settings.exe: opens the settings window of Torchlight Recompiled.
// The window itself lives in TorchlightRecomp.exe (--settings-app, see runtime/ui/launcher.cpp), so the
// settings code, fonts and game data reader exist only once; this small exe just starts it.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string>

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR args, int)
{
    wchar_t self[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameW(nullptr, self, DWORD(std::size(self)));
    std::wstring folder(self, n);
    folder = folder.substr(0, folder.find_last_of(L"\\/") + 1);
    const std::wstring exe = folder + L"TorchlightRecomp.exe";
    std::wstring cmd = L"\"" + exe + L"\" --settings-app";
    if (args && *args)
        cmd += L" " + std::wstring(args); // test options (--hidden, --test-keys, --test-shot) are passed on

    STARTUPINFOW si{ sizeof(si) };
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, folder.c_str(), &si, &pi))
    {
        MessageBoxW(nullptr, L"TorchlightRecomp.exe was not found next to Settings.exe.", L"Torchlight Recompiled", MB_OK | MB_ICONERROR);
        return 1;
    }
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}
