#include <stdafx.h>
#ifdef __x86_64__
#include <cpuid.h>
#endif
#include <cpu/guest_thread.h>
#include <gpu/video.h>
#include <kernel/function.h>
#include <kernel/memory.h>
#include <kernel/heap.h>
#include <kernel/xam.h>
#include <kernel/xex_loader.h>
#include <kernel/io/file_system.h>
#include <apu/audio.h>
#include <hid/hid.h>
#include <hid/input_script.h>
#include <user/config.h>
#include <user/paths.h>
#include <user/pc_overrides.h>
#include <ui/settings_menu.h>
#include <ui/launcher.h>
#include <user/game_import.h>
#include <os/logger.h>
#include <os/process.h>

#ifdef _WIN32
#include <timeapi.h>
#endif

// Torchlight runtime entry point. Based on UnleashedRecomp's main.cpp with the installer,
// mod loader, update checker, achievements, persistent storage and Sonic-specific startup
// removed. Loads default.xex, mounts game:\ and runs _xstart on a guest thread.

Memory g_memory;
Heap g_userHeap;

void InstallCrashHandler();
bool XeCryptSelfTest();

#ifdef __x86_64__
__attribute__((constructor(101), target("no-avx,no-avx2"), noinline))
void init()
{
    uint32_t eax, ebx, ecx, edx;
    __get_cpuid(1, &eax, &ebx, &ecx, &edx);
    if ((ecx & (1 << 28)) == 0)
    {
        printf("[*] CPU does not support the AVX instruction set.\n");
        std::_Exit(1);
    }
}
#endif

static void PrintUsage()
{
    printf("TorchlightRecomp.exe [--game <folder>] [--xex <file>] [--window] [--verbose] [--timeout <seconds>] [--quiet-files] [--shot <seconds> <file.bmp>] [--input-script <file>] [--input-pipe <file>] [--fps <n> (0 = uncapped)] [--no-vsync] [--audio-dump <file.wav>] [--mute] [--player-name <text>] [--resolution WxH] [--aa off|fxaa|fxaa_extreme] [--buttons playstation|xbox] [--fullscreen | --borderless | --windowed] [--display windowed|borderless|fullscreen] [--xbox-strings] [--config <file.toml>] [--settings-menu]\n");
}

int main(int argc, char* argv[])
{
#ifdef _WIN32
    timeBeginPeriod(1);
#endif

    os::process::CheckConsole();

#ifdef _WIN32
    // Step 8: real (physical) pixels for the window and swap chain on high-DPI screens (e.g. 4K at 150%).
    // SDL is told the same with SDL_HINT_WINDOWS_DPI_AWARENESS in Video::CreateHostDevice.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#endif

    const auto exeRoot = os::process::GetExecutableRoot();

    // Step 33: the Setup exe (release files appended to this exe) and the uninstaller run before
    // Config::Load: they never create settings or save folders. Their log goes to %TEMP%.
    {
        std::vector<Launcher::SetupFile> payload;
        const auto self = os::process::GetExecutablePath();
        bool uninstall = false;
        for (int i = 1; i < argc; i++)
            if (std::string_view(argv[i]) == "--uninstall")
                uninstall = true;
        if (uninstall || Launcher::FindSetupPayload(self, payload))
        {
            std::error_code ec;
            os::logger::Init(std::filesystem::temp_directory_path(ec) / (uninstall ? "Torchlight Recompiled Uninstall.log" : "Torchlight Recompiled Setup.log"));
            InstallCrashHandler();
            return uninstall ? Launcher::RunUninstall(exeRoot, argc, argv) : Launcher::RunSetup(self, payload, argc, argv);
        }
    }

    // Step 36: shareable build without game data - the first start turns the player's own copy into Torchlight.pak
    if (GameImport::Needed(exeRoot))
    {
        bool fromSettings = false;
        for (int i = 1; i < argc; i++)
            if (std::string_view(argv[i]) == "--settings-app")
                fromSettings = true;
        std::error_code ec;
        os::logger::Init(std::filesystem::temp_directory_path(ec) / "Torchlight Recompiled First Start.log");
        InstallCrashHandler();
        return Launcher::RunImport(exeRoot, argc, argv, fromSettings);
    }
    // --config <file>: use another settings file (tests use a copy so the author's settings never change).
    std::filesystem::path configOverride;
    bool settingsApp = false; // Step 29: --settings-app = the Settings.exe window
    for (int i = 1; i < argc; i++)
    {
        if (std::string_view(argv[i]) == "--config" && i + 1 < argc)
            configOverride = argv[i + 1];
        if (std::string_view(argv[i]) == "--settings-app")
            settingsApp = true;
    }
    Config::Load(exeRoot, configOverride);

    // Step 24: the log goes to <user>/logs (test runs with --config keep it next to the exe)
    const char* logName = settingsApp ? "Settings.log" : "TorchlightRecomp.log";
    std::optional<std::filesystem::path> logFile = exeRoot / logName;
    if (configOverride.empty())
    {
        std::error_code ec;
        std::filesystem::create_directories(Config::UserPath / "logs", ec);
        logFile = Config::UserPath / "logs" / logName;
    }
    if (settingsApp)
    {
        os::logger::Init(*logFile);
        InstallCrashHandler();
        return Launcher::Run(exeRoot, argc, argv);
    }
    uint32_t timeoutSeconds = 0;
    std::vector<uint32_t> peekAddresses; // --peek <hex guest address>: dumped at --timeout (debugging stalls)
    std::vector<std::pair<uint32_t, uint32_t>> mirrors; // --mirror <src> <dst>: copy a guest word every 1 ms (debug experiments only)
    std::vector<std::pair<uint32_t, std::filesystem::path>> shots; // --shot <seconds> <file.bmp>: save a presented frame
    std::filesystem::path inputPipe; // --input-pipe <file>: live commands appended to a file
    std::filesystem::path inputScript; // --input-script <file>: scripted pad input (see hid/input_script.h)
    std::filesystem::path setupOut, setupFolder; // Step 33: --make-setup <out.exe> <release folder>
    std::filesystem::path packOut;     // Step 27: --pack
    std::vector<std::pair<std::filesystem::path, std::string>> packSources;

    for (int i = 1; i < argc; i++)
    {
        std::string_view arg = argv[i];
        auto next = [&]() -> const char* { return (i + 1 < argc) ? argv[++i] : ""; };

        if (arg == "--config") { next(); }
        else if (arg == "--game") { Config::GamePath = next(); Config::XexPath = Config::GamePath / "default.xex"; }
        else if (arg == "--xex") Config::XexPath = next();
        else if (arg == "--window") Config::Window = true;
        else if (arg == "--headless") Config::Window = false;
        else if (arg == "--console") os::process::ShowConsole();
        else if (arg == "--verbose") Config::Verbose = true;
        else if (arg == "--quiet-files") Config::LogFileAccess = false;
        else if (arg == "--timeout") timeoutSeconds = uint32_t(atoi(next()));
        else if (arg == "--peek") peekAddresses.push_back(uint32_t(strtoul(next(), nullptr, 16)));
        else if (arg == "--mirror") { uint32_t s = uint32_t(strtoul(next(), nullptr, 16)); mirrors.emplace_back(s, uint32_t(strtoul(next(), nullptr, 16))); }
        else if (arg == "--shot") { uint32_t t = uint32_t(atoi(next())); shots.emplace_back(t, std::filesystem::path(next())); }
        else if (arg == "--input-script") inputScript = next();
        else if (arg == "--input-pipe") inputPipe = next();
        else if (arg == "--fps") Config::FpsLimit = atoi(next());
        else if (arg == "--no-vsync") Config::VSync = false;
        else if (arg == "--mute") Config::MasterVolume = 0.0f;
        else if (arg == "--player-name") Config::PlayerName = next();
        else if (arg == "--audio-dump") Config::AudioDump = next();
        else if (arg == "--resolution") Config::SetResolution(next());
        else if (arg == "--aa" || arg == "--antialiasing") Config::SetAntiAliasing(next());
        else if (arg == "--buttons" || arg == "--button-style") Config::SetButtonStyle(next());
        else if (arg == "--fullscreen") Config::Display = Config::DisplayMode::Fullscreen;
        else if (arg == "--borderless") Config::Display = Config::DisplayMode::Borderless;
        else if (arg == "--windowed") Config::Display = Config::DisplayMode::Windowed;
        else if (arg == "--display") Config::SetDisplayMode(next());
        else if (arg == "--settings-menu") SettingsMenu::OpenAtStart();
        else if (arg == "--xbox-strings") Config::PcStrings = false;
        else if (arg == "--make-setup") { setupOut = next(); setupFolder = next(); }
        else if (arg == "--make-shareable")
        {
            // Step 36: TorchlightRecomp.exe --make-shareable <out folder> <release folder> <readme>
            std::filesystem::path out = next(), release = next(), readme = next();
            const bool withCover = i + 1 < argc && std::string_view(argv[i + 1]) == "--with-cover";
            os::logger::Init(*logFile);
            const bool ok = GameImport::MakeShareable(out, release, readme, withCover);
            os::logger::Flush();
            return ok ? 0 : 1;
        }
        else if (arg == "--pack")
        {
            // Step 27: TorchlightRecomp.exe --pack <out.pak> <folder> <prefix> [<folder> <prefix> ...] (release tool)
            packOut = next();
            while (i + 2 < argc)
            {
                std::filesystem::path folder = next();
                packSources.emplace_back(folder, std::string(next()));
            }
        }
        else if (arg == "--help" || arg == "-h") { PrintUsage(); return 0; }
        else printf("Unknown argument: %s\n", argv[i]);
    }

    os::logger::g_verbose = Config::Verbose;
    os::logger::Init(*logFile);
    InstallCrashHandler();

    if (!setupOut.empty())
    {
        const bool ok = Launcher::MakeSetup(setupOut, setupFolder);
        os::logger::Flush();
        return ok ? 0 : 1;
    }
    if (!packOut.empty())
    {
        const bool ok = FileSystem::BuildPak(packOut, packSources);
        os::logger::Flush();
        return ok ? 0 : 1;
    }

    // Step 39: the game is played with a controller only: ask for one first. Test runs (hidden window,
    // input scripts / pipes, --config test files) never ask.
    if (((Config::Window && inputScript.empty() && inputPipe.empty() && configOverride.empty()) || getenv("TL_TEST_NO_PAD")) && !Launcher::WaitForController(exeRoot, argc, argv))
    {
        os::logger::Flush();
        return 0;
    }

    LOGN("Torchlight Recompiled runtime (step 8 build " __DATE__ " " __TIME__ ")");
    LOGFN("Game folder: {}", (const char*)Config::GamePath.u8string().c_str());
    LOGFN("XEX:         {}", (const char*)Config::XexPath.u8string().c_str());
    LOGFN("User folder: {}", (const char*)Config::UserPath.u8string().c_str());

    if (g_memory.base == nullptr)
    {
        LOGN_ERROR("Could not reserve 4 GB of guest memory.");
        return 1;
    }
    LOGFN("Guest memory at host 0x{:X}", (uintptr_t)g_memory.base);

    LOGFN("XeCrypt SHA self test: {}", XeCryptSelfTest() ? "OK" : "FAILED");

    g_userHeap.Init();
    FileSystem::Init();
    Video::PrefetchHiresTextures(); // Step 22: AI-upscaled UI textures, decoded in the background

#ifdef _WIN32
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif
    SDL_SetMainReady();
    hid::Init(!Config::Window || !inputScript.empty() || !inputPipe.empty()); // Step 10: test runs never touch real pads
    PcOverrides::Apply(); // Step 7: PC wording / button names / no Xbox LIVE menu entries (writes <user>/game_overlay); Step 34: after hid::Init (pad type)
    if (!inputScript.empty())
        InputScript::Load(inputScript);
    if (!inputPipe.empty())
        InputScript::OpenPipe(inputPipe);
    XAudioInitializeSystem();

    if (!XexLoadExecutable(Config::XexPath))
    {
        LOGN_ERROR("Failed to load the XEX. Check game_path / xex_path in TorchlightRecomp.toml.");
        return 1;
    }

    KernelStartTimeStampUpdater();

    if (!mirrors.empty())
    {
        LOGFN("DEBUG: {} --mirror rule(s) active", mirrors.size());
        std::thread([mirrors]
        {
            while (true)
            {
                for (auto [s, d] : mirrors)
                    *(uint32_t*)g_memory.Translate(d) = *(uint32_t*)g_memory.Translate(s);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }).detach();
    }

    // The D3D replacement needs the host device even without --window (the window is then hidden).
    if (!Video::CreateHostDevice())
    {
        LOGN_ERROR("Could not create the Vulkan device; the game cannot render.");
        return 1;
    }

    std::atomic<bool> guestDone = false;
    std::thread guestMain([&]
    {
        LOGFN("Starting guest entry point _xstart at 0x{:08X}", g_xex.entryPoint);
        uint32_t result = GuestThread::Start({ g_xex.entryPoint, 0, 0, 0, std::max<uint32_t>(g_xex.defaultStackSize, 0x100000) });
        LOGFN("Guest main thread returned {}", result);
        guestDone = true;
    });

    const auto start = std::chrono::steady_clock::now();
    while (!guestDone)
    {
        if (Video::IsCreated())
        {
            SDL_Event event;
            while (SDL_PollEvent(&event))
            {
                if (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_RETURN && (event.key.keysym.mod & KMOD_ALT) && !event.key.repeat)
                    Video::ToggleFullscreen();
                else if (event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_F1 && !event.key.repeat)
                    SettingsMenu::Toggle(); // Step 8: PC settings menu anywhere (also the PS / Guide button)
                SettingsMenu::OnPadPromptEvent(event); // Step 40: keyboard works in the controller prompt
                if (Config::KeyboardMouse)
                    SettingsMenu::OnSDLEvent(event); // Step 13: controller only - the settings menu ignores the mouse too
                if (event.type == SDL_QUIT)
                {
                    LOGN("Window closed, exiting.");
                    os::logger::Flush();
                    std::_Exit(0);
                }
            }
        }
        // Window changes requested by the settings menu (SDL window calls belong on this thread).
        Video::ApplyPendingDisplayMode();
        std::this_thread::sleep_for(std::chrono::milliseconds(8));

        if (!InputScript::Update())
        {
            LOGFN("Input script quit ({} frames presented).", Video::GetPresentedFrameCount());
            GuestThread::DumpAll();
            os::logger::Flush();
            std::_Exit(0);
        }

        // Presentation happens on the guest render thread (Swap/Present hooks); here we only
        // pump window events and schedule test screenshots.
        const auto elapsedSeconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count();
        for (auto it = shots.begin(); it != shots.end();)
        {
            if (uint64_t(elapsedSeconds) >= it->first)
            {
                LOGFN("Screenshot requested at {}s ({} frames presented so far): {}", elapsedSeconds, Video::GetPresentedFrameCount(),
                    (const char*)it->second.u8string().c_str());
                Video::RequestScreenshot(it->second);
                it = shots.erase(it);
            }
            else
            {
                ++it;
            }
        }

        if (timeoutSeconds && std::chrono::steady_clock::now() - start > std::chrono::seconds(timeoutSeconds))
        {
            LOGFN("--timeout {}s reached, guest still running ({} frames presented).", timeoutSeconds, Video::GetPresentedFrameCount());
            GuestThread::DumpAll();
            for (uint32_t a : peekAddresses)
            {
                auto* w = (be<uint32_t>*)g_memory.Translate(a & ~3u);
                LOGFN("  peek 0x{:08X}: {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}", a & ~3u,
                    w[0].get(), w[1].get(), w[2].get(), w[3].get(), w[4].get(), w[5].get(), w[6].get(), w[7].get());
            }
            LOGN("Exiting.");
            os::logger::Flush();
            std::_Exit(2);
        }
    }

    guestMain.join();
    os::logger::Flush();
    std::_Exit(0);
}
