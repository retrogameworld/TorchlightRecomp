#pragma once

// Step 29 - the settings window of Settings.exe (Settings.exe starts TorchlightRecomp.exe --settings-app).
// Torchlight art in the background, every display option of the in-game PC settings menu and the
// save location (game folder / Documents / AppData). Works with the mouse, keyboard and a controller.
//
// Step 33 - the same window is the installer and the uninstaller:
//  * "Torchlight Recompiled Setup.exe" = TorchlightRecomp.exe with the release files appended (MakeSetup);
//    when the exe finds them at its end it runs as the installer (install folder, shortcuts, progress,
//    a per-user "Installed apps" entry).
//  * TorchlightRecomp.exe --uninstall (the "Installed apps" entry) removes the game; saves only if asked.
namespace Launcher
{
    // Runs the window until it is closed. Call after Config::Load and the logger; returns the exit code.
    int Run(const std::filesystem::path& exeRoot, int argc, char* argv[]);

    struct SetupFile { std::string name; uint64_t offset = 0, size = 0; };
    // True if `exe` carries setup files (it is a Setup exe).
    bool FindSetupPayload(const std::filesystem::path& exe, std::vector<SetupFile>& files);
    // TorchlightRecomp.exe --make-setup <out.exe> <release folder>: writes the Setup exe (progress every 5 %).
    bool MakeSetup(const std::filesystem::path& out, const std::filesystem::path& folder);
    int RunSetup(const std::filesystem::path& setupExe, const std::vector<SetupFile>& files, int argc, char* argv[]);
    int RunUninstall(const std::filesystem::path& exeRoot, int argc, char* argv[]);
    // Step 36: first start of the shareable build (no Torchlight.pak yet, a "game" folder): asks for the
    // player's own game copy and builds Torchlight.pak from it (user/game_import.h).
    // Step 39: with no controller plugged in, shows "please plug in a controller" (Continue / Quit, keyboard
    // works); returns true to start the game (a controller was plugged in), false to quit.
    bool WaitForController(const std::filesystem::path& exeRoot, int argc, char* argv[]);
    int RunImport(const std::filesystem::path& exeRoot, int argc, char* argv[], bool fromSettings);
}
