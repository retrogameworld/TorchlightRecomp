#pragma once

// Torchlight runtime settings. Replaces UnleashedRecomp's large Sonic options system
// (config.cpp/config_def.h + locale) with a small TOML file next to the exe:
// TorchlightRecomp.toml (created with defaults on first run).

namespace Config
{
    // Folder that "game:\" and "d:\" map to (the extracted XBLA package). Read only.
    inline std::filesystem::path GamePath;
    // The XEX to load. Default: <GamePath>/default.xex
    inline std::filesystem::path XexPath;
    // Writable folder for saves, cache:\ and logs. Default: <exe folder>/user
    inline std::filesystem::path UserPath;

    inline uint32_t Language = 1;          // XGetLanguage: 1 = English
    inline bool TraceImports = true;       // log the first call of every kernel/XAM import
    inline bool Verbose = false;           // extra per-call logging (file opens etc.)
    inline bool LogFileAccess = true;      // log every NtCreateFile/NtOpenFile path
    inline bool Window = true;             // create the SDL window + Vulkan device at startup
    inline float MasterVolume = 1.0f;
    inline bool Surround = false;
    inline bool Vibration = true;
    inline bool AllowBackgroundInput = false; // background_input: physical pad works while the window is not focused
    inline bool KeyboardMouse = false;     // Step 13: keyboard_mouse: PC keyboard / mouse play (off: controller only, the author's choice)
    inline bool VSync = true;              // FIFO present mode (false = immediate if supported)
    inline int32_t FpsLimit = 120;         // CPU frame cap at Present (0 = uncapped)
    inline std::string PlayerName = "";    // XamShowKeyboardUI result ("" = keep the game's default text)
    inline std::string PetName = "";       // same for the pet name prompt
    inline std::string AudioDump = "";     // write the mixed audio output to this WAV file ("" = off)

    // Step 7 - PC polish, Step 8 - in-game PC settings menu (every key below can be changed there).
    // Render resolution. The game itself still works in 1280x720 (its UI layout, viewports, resolves);
    // every render target, depth buffer, viewport, scissor, clear and resolve is scaled on the host per
    // axis (like Xenia's draw_resolution_scale_x/y), so 3D and UI are rasterized at the render size.
    enum class ResolutionMode { Auto, Native, Fixed, Custom };
    inline ResolutionMode Resolution = ResolutionMode::Auto; // auto = follows the window / screen size
    inline uint32_t RenderWidth = 1920;    // ResolutionMode::Fixed
    inline uint32_t RenderHeight = 1080;
    inline float ResolutionScaleX = 1.5f;  // ResolutionMode::Custom (resolution = "custom")
    inline float ResolutionScaleY = 1.5f;
    enum class DisplayMode { Windowed, Borderless, Fullscreen };
    inline DisplayMode Display = DisplayMode::Borderless; // Step 28: borderless by default. Fullscreen = exclusive (changes the monitor mode)
    inline uint32_t FullscreenRefresh = 0;  // exclusive fullscreen refresh rate in Hz (0 = desktop rate)
    inline uint32_t WindowWidth = 0;       // 0 = automatic (16:9, about 3/4 of the screen)
    inline uint32_t WindowHeight = 0;
    enum class AntiAliasing { Off, Fxaa, FxaaExtreme };
    inline AntiAliasing AntiAliasingMode = AntiAliasing::FxaaExtreme;
    enum class ButtonStyle { PlayStation, Xbox };
    inline ButtonStyle Buttons = ButtonStyle::PlayStation;
    // Issue #1: which button pictures to show. Auto = follow the controller in use (Step 34), or always one style.
    enum class ButtonIconMode { Auto, PlayStation, Xbox };
    inline ButtonIconMode ButtonIcons = ButtonIconMode::Auto;
    const char* ButtonIconModeText(ButtonIconMode mode); // "auto" / "playstation" / "xbox"
    // Applies ButtonIcons (forced style, or `detected` in Auto) to Buttons; true if Buttons changed.
    bool ApplyButtonIcons(ButtonStyle detected);
    inline bool PcStrings = true;          // replace Xbox 360 / Xbox LIVE wording with PC wording

    // Path of the toml that was loaded (--config <file> picks another one, used by tests).
    inline std::filesystem::path ConfigPath;

    // Values as they are stored in the toml. Command line options only change the live values above;
    // the settings menu changes both and Save() writes these (so test options are never saved).
    struct Stored
    {
        ResolutionMode resolution = ResolutionMode::Auto;
        uint32_t renderWidth = 1920, renderHeight = 1080;
        float scaleX = 1.5f, scaleY = 1.5f;
        DisplayMode display = DisplayMode::Borderless; // Step 28
        uint32_t fullscreenRefresh = 0;
        bool vsync = true;
        int32_t fpsLimit = 120;
        AntiAliasing antiAliasing = AntiAliasing::FxaaExtreme;
        ButtonStyle buttons = ButtonStyle::PlayStation;
        ButtonIconMode buttonIcons = ButtonIconMode::Auto;
        bool pcStrings = true;
        bool vibration = true;
    };
    inline Stored Saved;

    void SetResolution(const std::string& text);   // "auto", "native", "custom", "1920x1080", "1080p", ...
    std::string ResolutionText(ResolutionMode mode, uint32_t w, uint32_t h);
    void SetAntiAliasing(const std::string& text);
    void SetButtonStyle(const std::string& text);
    void SetDisplayMode(const std::string& text);  // "windowed", "borderless", "fullscreen"
    const char* DisplayModeText(DisplayMode mode);
    const char* AntiAliasingText(AntiAliasing mode);
    // Writes Saved to ConfigPath: only the lines of these keys are replaced (missing ones appended),
    // comments and every other line stay as they are.
    bool Save();
    // Load(exeRoot, override): override = --config <file> (empty = <exe folder>/TorchlightRecomp.toml)
    void Load(const std::filesystem::path& exeRoot, const std::filesystem::path& configOverride = {});

    // Step 29: where saves, settings, logs and caches live in the release layout (exe + Torchlight.pak).
    // Chosen in Settings.exe, remembered in HKCU\Software\Torchlight Recompiled (no file next to the
    // exe); default = the "UserData" folder inside the game folder.
    enum class DataLocation { GameFolder, Documents, AppData };
    DataLocation GetDataLocation();
    bool SetDataLocation(DataLocation location);
    void ClearDataLocation(); // Step 33: the uninstaller forgets the choice
    const char* DataLocationText(DataLocation location);
    std::filesystem::path DataFolder(const std::filesystem::path& exeRoot, DataLocation location);
    // Step 31: moves every file of `from` to `to` (same relative paths, `to` ends up an exact copy, then `from`
    // is removed; nothing is removed if a copy fails). `keep` (relative) is neither copied nor touched in `to`
    // (the open Settings log). Returns the files moved, -1 on error.
    int MoveUserData(const std::filesystem::path& from, const std::filesystem::path& to, const std::filesystem::path& keep = {});
}
