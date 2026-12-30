// Step 29 - Settings.exe window, Step 33 - installer (Setup exe) and uninstaller. See launcher.h.
//
// A plain SDL window drawn with SDL_Renderer + Dear ImGui draw lists (no Vulkan, no game code). The
// look matches the in-game PC settings menu (UiStyle panel, the game's own fonts read from pak.zip).
// Background: the game's loading screen art (media/UI/loading.dds), using the AI-upscaled copy from
// Step 22 (hires/<FNV-1a 64 of the DDS>.png in the pak). Nothing from the game is in the exe.
#include <stdafx.h>
#include "launcher.h"
#include "ui_style.h"
#include <imgui.h>
#include <backends/imgui_impl_sdlrenderer2.h>
#include <stb_image.h>
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#include <stb_image_resize2.h>
#include <kernel/io/file_system.h>
#include <user/config.h>
#include <user/pc_overrides.h>
#include <os/logger.h>
#include <os/process.h>
#include <user/game_import.h>
#ifdef _WIN32
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#endif

namespace
{
    std::filesystem::path g_exeRoot;
    SDL_Renderer* g_renderer = nullptr;
    ImFont* g_body = nullptr;
    ImFont* g_small = nullptr;
    ImFont* g_title = nullptr;
    ImFont* g_big = nullptr;
    std::vector<uint8_t> g_bodyFont, g_titleFont;
    int g_selected = 0;
    std::string g_status;
    double g_statusTime = -100;
    bool g_quit = false;
    bool g_play = false;
    Config::DataLocation g_location = Config::DataLocation::GameFolder;
    bool g_testRun = false; // hidden test runs never open other windows

    // background (decoded on a worker thread, uploaded on the main thread)
    std::vector<uint8_t> g_bgPixels;
    int g_bgW = 0, g_bgH = 0;
    std::atomic<bool> g_bgReady{ false };
    std::atomic<bool> g_bgDone{ false }; // Step 36: finished, with or without art (no art before the game is imported)
    SDL_Texture* g_bgTexture = nullptr;
    double g_bgShownAt = -1;

    double Now()
    {
        static const auto start = std::chrono::steady_clock::now();
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    }

    void SetStatus(std::string s)
    {
        LOGFN("[settings] {}", s);
        g_status = std::move(s);
        g_statusTime = Now();
    }

    int Cycle(int index, int count, int dir) { return ((index + dir) % count + count) % count; }

    std::string U8(const std::filesystem::path& p) { return (const char*)p.u8string().c_str(); }

    void Save()
    {
        if (!Config::Save())
            SetStatus("Could not save the settings.");
    }

    // --- background ------------------------------------------------------------------------------
    // Step 38: the art can come from another place than the game pak (the player's own game copy while the
    // shareable build imports it) and can be replaced while the window is open.
    std::mutex g_bgMutex;
    bool g_bgPending = false;          // g_bgPixels holds new art for the main thread (g_bgMutex)
    int g_winW = 0, g_winH = 0;
    std::optional<std::filesystem::path> g_fontReload; // g_bgMutex

    std::atomic<bool> g_hasCover{ false }; // Step 42: the background is the author's cover picture (no big title text)

    // Step 42: launcher/cover.png in the player's own pak (the author's cover picture; never in the shareable
    // build): a blurred, darkened copy fills the window, the picture itself stands on the left.
    bool ComposeCover(int W, int H, const std::vector<uint8_t>& png)
    {
        int w = 0, h = 0, n = 0;
        stbi_uc* src = stbi_load_from_memory(png.data(), int(png.size()), &w, &h, &n, 4);
        if (!src)
            return false;
        const float u = float(H) / 720.0f;
        std::vector<uint8_t> out(size_t(W) * H * 4);
        {
            // background: cover-cropped to the window, then blurred (down + up) and darkened
            const float aspect = float(W) / float(H);
            int cw = w, ch = int(w / aspect), cx = 0, cy = (h - ch) / 2;
            if (ch > h) { ch = h; cw = int(h * aspect); cx = (w - cw) / 2; cy = 0; }
            const int sw = std::max(8, W / 28), sh = std::max(8, H / 28);
            std::vector<uint8_t> blur(size_t(sw) * sh * 4); // ("small" is a Windows macro)
            stbir_resize_uint8_srgb(src + (size_t(cy) * w + cx) * 4, cw, ch, w * 4, blur.data(), sw, sh, sw * 4, STBIR_RGBA);
            stbir_resize_uint8_srgb(blur.data(), sw, sh, sw * 4, out.data(), W, H, W * 4, STBIR_RGBA);
            for (size_t i = 0; i < out.size(); i += 4)
                for (int c = 0; c < 3; c++)
                    out[i + c] = uint8_t(out[i + c] * 0.42f);
        }
        {
            // the picture, as tall as the window allows, centred left of the settings panel
            const int fh = int(H * 0.94f), fw = int(float(w) * fh / h);
            const int left = int(W - 560 * u);
            const int fx = std::max(0, (left - fw) / 2), fy = (H - fh) / 2;
            std::vector<uint8_t> pic(size_t(fw) * fh * 4);
            stbir_resize_uint8_srgb(src, w, h, w * 4, pic.data(), fw, fh, fw * 4, STBIR_RGBA);
            const int border = std::max(2, int(3 * u));
            for (int y = -border; y < fh + border; y++)
                for (int x = -border; x < fw + border; x++)
                {
                    const int X = fx + x, Y = fy + y;
                    if (X < 0 || Y < 0 || X >= W || Y >= H)
                        continue;
                    uint8_t* d = &out[(size_t(Y) * W + X) * 4];
                    if (x < 0 || y < 0 || x >= fw || y >= fh)
                    {
                        d[0] = 120; d[1] = 88; d[2] = 44; // the gold-dark frame colour
                        continue;
                    }
                    memcpy(d, &pic[(size_t(y) * fw + x) * 4], 3);
                }
        }
        stbi_image_free(src);
        for (size_t i = 3; i < out.size(); i += 4)
            out[i] = 255;
        std::lock_guard lock(g_bgMutex);
        g_bgPixels = std::move(out);
        g_bgW = W;
        g_bgH = H;
        g_bgPending = true;
        g_bgReady = true;
        g_hasCover = true;
        LOGN("[settings] background: cover picture");
        return true;
    }

    void LoadBackground(int W, int H, std::filesystem::path zip, std::vector<std::filesystem::path> hiresDirs)
    {
        struct Done { ~Done() { g_bgDone = true; } } done;
        if (std::vector<uint8_t> cover; FileSystem::ReadHostFile(zip.parent_path() / "launcher" / "cover.png", cover) && ComposeCover(W, H, cover))
            return;
        // Step 43: shareable build: a cover picture the player put in the "game" folder (cover.png / .jpg)
        for (const char* name : { "cover.png", "cover.jpg", "cover.jpeg" })
            if (std::vector<uint8_t> cover; !g_exeRoot.empty() && FileSystem::ReadHostFile(GameImport::InputFolder(g_exeRoot) / name, cover) && ComposeCover(W, H, cover))
                return;        std::vector<uint8_t> dds;
        if (!PcOverrides::ReadZipEntry(zip, "media/UI/loading.dds", dds))
        {
            LOGN_WARNING("[settings] media/UI/loading.dds not found");
            return;
        }
        uint64_t hash = 0xCBF29CE484222325ull;
        for (uint8_t b : dds)
            hash = (hash ^ b) * 0x100000001B3ull;
        const std::string name = fmt::format("{:016X}.png", hash);
        std::vector<uint8_t> png, decoded;
        bool found = false;
        for (const auto& dir : hiresDirs)
            if (FileSystem::ReadHostFile(dir / name, png)) { found = true; break; }
        int w = 0, h = 0, n = 0;
        stbi_uc* rgba = nullptr;
        if (found)
            rgba = stbi_load_from_memory(png.data(), int(png.size()), &w, &h, &n, 4);
        else if (GameImport::DecodeDds(dds, w, h, decoded))
            LOGN("[settings] background art: original (not upscaled yet)");
        else
            return;
        const uint8_t* pixels = rgba ? rgba : decoded.data();
        if (!pixels || w <= 0 || h <= 0)
            return;
        // the painting inside the 1024x1024 texture (its frame cut off), then cropped to the window shape
        const float s = float(w) / 1024.0f;
        float x0 = 34 * s, y0 = 16 * s, x1 = 995 * s, y1 = 706 * s;
        const float aspect = float(W) / float(H);
        if ((x1 - x0) / (y1 - y0) > aspect)
        {
            const float cw = (y1 - y0) * aspect;
            x0 += ((x1 - x0) - cw) * 0.5f;
            x1 = x0 + cw;
        }
        else
        {
            const float ch = (x1 - x0) / aspect;
            y0 += ((y1 - y0) - ch) * 0.3f; // keep the ogre's face
            y1 = y0 + ch;
        }
        const int cx = int(x0), cy = int(y0), cw = std::max(1, int(x1 - x0)), ch = std::max(1, int(y1 - y0));
        std::vector<uint8_t> out(size_t(W) * H * 4);
        stbir_resize_uint8_srgb(pixels + (size_t(cy) * w + cx) * 4, cw, ch, w * 4, out.data(), W, H, W * 4, STBIR_RGBA);
        if (rgba)
            stbi_image_free(rgba);
        for (size_t i = 3; i < out.size(); i += 4)
            out[i] = 255;
        std::lock_guard lock(g_bgMutex);
        g_bgPixels = std::move(out);
        g_bgW = W;
        g_bgH = H;
        g_bgPending = true;
        g_bgReady = true;
    }

    // Step 38: new art + fonts from zip (pak.zip of the game), applied by the window when ready
    void RequestArt(const std::filesystem::path& zip, std::vector<std::filesystem::path> hiresDirs)
    {
        if (g_winW <= 0)
            return;
        {
            std::lock_guard lock(g_bgMutex);
            g_fontReload = zip;
        }
        std::thread([zip, hiresDirs, w = g_winW, h = g_winH] { LoadBackground(w, h, zip, hiresDirs); }).detach();
    }

    // Step 38: our own drifting embers and glow, for the windows that have no game art yet
    void DrawEmbers(ImDrawList* dl, float W, float H, float u, double now)
    {
        const ImVec2 c(W * 0.28f, H * 0.95f);
        for (int r = 6; r >= 1; r--)
            dl->AddCircleFilled(c, W * 0.09f * r, IM_COL32(180, 70, 20, 10), 64);
        for (int i = 0; i < 70; i++)
        {
            uint32_t s = uint32_t(i + 1) * 2654435761u;
            auto rnd = [&s] { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return float(s & 0xFFFF) / 65535.0f; };
            const float speed = 0.04f + rnd() * 0.08f, phase = rnd(), x0 = rnd(), sway = rnd() * 6.28f, size = 1.0f + rnd() * 2.5f;
            const float t = float(std::fmod(now * speed + phase, 1.0));
            const float x = (x0 * 0.62f + 0.03f) * W + std::sin(float(now) * 0.7f + sway) * 18.0f * u;
            const float y = H * (1.05f - t * 1.1f);
            const int a = int(220 * std::sin(t * 3.14159f));
            dl->AddCircleFilled(ImVec2(x, y), size * u * 2.2f, IM_COL32(255, 120, 30, a / 4), 12);
            dl->AddCircleFilled(ImVec2(x, y), size * u, IM_COL32(255, 190, 90, a), 8);
        }
    }

    // --- options ---------------------------------------------------------------------------------
    struct Row
    {
        const char* label;
        std::function<std::string()> help;
        std::function<std::string()> value;
        std::function<void(int)> change;
        std::function<bool()> enabled;
        bool isButton = false;
        bool noArrows = false; // Step 33: a value that is chosen in a dialog (the install folder)
    };

    struct ResOption { Config::ResolutionMode mode; uint32_t w, h; std::string name; };
    std::vector<ResOption> g_resOptions;
    std::vector<uint32_t> g_refreshRates;
    SDL_DisplayMode g_desktop{};
    const int kFps[] = { 30, 60, 120, 144, 165, 240, 0 };

    int ResIndex()
    {
        for (size_t i = 0; i < g_resOptions.size(); i++)
        {
            const auto& o = g_resOptions[i];
            if (o.mode == Config::Resolution && (o.mode != Config::ResolutionMode::Fixed || (o.w == Config::RenderWidth && o.h == Config::RenderHeight)))
                return int(i);
        }
        return -1;
    }

    void ChangeLocation(int dir)
    {
        using Config::DataLocation;
        const DataLocation next = DataLocation(Cycle(int(g_location), 3, dir));
        const auto from = Config::UserPath;
        const auto to = Config::DataFolder(g_exeRoot, next);
        std::error_code ec;
        std::filesystem::create_directories(to / "config", ec);
        if (ec)
        {
            SetStatus("That folder cannot be written to.");
            return;
        }
        Save();
        // Step 31: moved, not copied (no duplicates); the log continues in the new folder
        const std::filesystem::path logRel = std::filesystem::path("logs") / "Settings.log";
        std::filesystem::create_directories(to / "logs", ec);
        os::logger::Reopen(to / logRel);
        const int copied = Config::MoveUserData(from, to, logRel);
        if (copied < 0 || !Config::SetDataLocation(next))
        {
            os::logger::Reopen(from / logRel);
            SetStatus("Could not move the saves there.");
            return;
        }
        g_location = next;
        Config::UserPath = to;
        Config::ConfigPath = to / "config" / "settings.dat";
        LOGFN("[settings] data location {} ({} files moved from {})", U8(to), copied, U8(from));
        SetStatus("Saves and settings moved to the new folder.");
    }

    void OpenFolder()
    {
        if (g_testRun)
        {
            SetStatus("(test run: File Explorer not opened)");
            return;
        }
#ifdef _WIN32
        ShellExecuteW(nullptr, L"open", Config::UserPath.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#endif
    }

    std::vector<Row> BuildRows()
    {
        std::vector<Row> rows;
        rows.push_back({ "Display Mode",
            [] { return std::string("Windowed, borderless fullscreen (desktop resolution) or exclusive fullscreen (switches the monitor to the chosen resolution and refresh rate)."); },
            [] {
                switch (Config::Display)
                {
                case Config::DisplayMode::Windowed: return std::string("Windowed");
                case Config::DisplayMode::Borderless: return std::string("Borderless Fullscreen");
                default: return std::string("Fullscreen (Exclusive)");
                }
            },
            [](int dir) {
                Config::Display = Config::DisplayMode(Cycle(int(Config::Display), 3, dir));
                Config::Saved.display = Config::Display;
                Save();
            },
            [] { return true; } });

        rows.push_back({ "Resolution",
            [] { return std::string("Render resolution. Auto follows the window or screen size. The game keeps its layout; 3D and menus are drawn at this size."); },
            [] {
                const int i = ResIndex();
                return i >= 0 ? g_resOptions[i].name : fmt::format("{}x{}", Config::RenderWidth, Config::RenderHeight);
            },
            [](int dir) {
                const auto& o = g_resOptions[Cycle(std::max(0, ResIndex()), int(g_resOptions.size()), dir)];
                Config::Resolution = o.mode;
                if (o.mode == Config::ResolutionMode::Fixed)
                {
                    Config::RenderWidth = o.w;
                    Config::RenderHeight = o.h;
                }
                Config::Saved.resolution = Config::Resolution;
                Config::Saved.renderWidth = Config::RenderWidth;
                Config::Saved.renderHeight = Config::RenderHeight;
                Save();
            },
            [] { return true; } });

        rows.push_back({ "Refresh Rate",
            [] { return std::string("Monitor refresh rate in exclusive fullscreen (Display Mode = Fullscreen). Desktop keeps the current rate."); },
            [] {
                if (Config::FullscreenRefresh == 0)
                    return fmt::format("Desktop ({} Hz)", g_desktop.refresh_rate);
                return fmt::format("{} Hz", Config::FullscreenRefresh);
            },
            [](int dir) {
                std::vector<uint32_t> rates = g_refreshRates;
                rates.insert(rates.begin(), 0u);
                int index = 0;
                for (size_t i = 0; i < rates.size(); i++) if (rates[i] == Config::FullscreenRefresh) index = int(i);
                Config::FullscreenRefresh = rates[Cycle(index, int(rates.size()), dir)];
                Config::Saved.fullscreenRefresh = Config::FullscreenRefresh;
                Save();
            },
            [] { return Config::Display == Config::DisplayMode::Fullscreen; } });

        rows.push_back({ "V-Sync",
            [] { return std::string("Wait for the monitor refresh when showing a frame (no tearing). Off gives the lowest latency."); },
            [] { return std::string(Config::VSync ? "On" : "Off"); },
            [](int) {
                Config::VSync = !Config::VSync;
                Config::Saved.vsync = Config::VSync;
                Save();
            },
            [] { return true; } });

        rows.push_back({ "FPS Limit",
            [] { return std::string("Frame rate cap. The game runs at the same speed at any frame rate (60 is the console's rate)."); },
            [] { return Config::FpsLimit <= 0 ? std::string("Unlimited") : fmt::format("{} fps", Config::FpsLimit); },
            [](int dir) {
                int index = 2;
                for (int i = 0; i < int(std::size(kFps)); i++) if (kFps[i] == std::max(0, Config::FpsLimit)) index = i;
                Config::FpsLimit = kFps[Cycle(index, int(std::size(kFps)), dir)];
                Config::Saved.fpsLimit = Config::FpsLimit;
                Save();
            },
            [] { return true; } });

        rows.push_back({ "Anti-Aliasing",
            [] { return std::string("FXAA smooths jagged edges of the 3D scene (menus and text stay sharp). Extreme is the strongest."); },
            [] {
                switch (Config::AntiAliasingMode)
                {
                case Config::AntiAliasing::Off: return std::string("Off");
                case Config::AntiAliasing::Fxaa: return std::string("FXAA");
                default: return std::string("FXAA Extreme");
                }
            },
            [](int dir) {
                Config::AntiAliasingMode = Config::AntiAliasing(Cycle(int(Config::AntiAliasingMode), 3, dir));
                Config::Saved.antiAliasing = Config::AntiAliasingMode;
                Save();
            },
            [] { return true; } });

        rows.push_back({ "Vibration",
            [] { return std::string("Controller rumble."); },
            [] { return std::string(Config::Vibration ? "On" : "Off"); },
            [](int) {
                Config::Vibration = !Config::Vibration;
                Config::Saved.vibration = Config::Vibration;
                Save();
            },
            [] { return true; } });

        // Issue #1: same option as in the game's PC Settings
        rows.push_back({ "Button Icons",
            [] { return std::string("Button pictures in the game. Auto follows the controller in use."); },
            [] {
                switch (Config::ButtonIcons)
                {
                case Config::ButtonIconMode::PlayStation: return std::string("PlayStation");
                case Config::ButtonIconMode::Xbox: return std::string("Xbox");
                default: return std::string("Auto");
                }
            },
            [](int dir) {
                Config::ButtonIcons = Config::ButtonIconMode(Cycle(int(Config::ButtonIcons), 3, dir));
                Config::Saved.buttonIcons = Config::ButtonIcons;
                Save();
            },
            [] { return true; } });

        rows.push_back({ "Save Location",
            [] { return "Saves, settings and logs are kept in " + U8(Config::UserPath) + ". Changing this moves them there."; },
            [] {
                switch (g_location)
                {
                case Config::DataLocation::Documents: return std::string("Documents");
                case Config::DataLocation::AppData: return std::string("AppData");
                default: return std::string("Game Folder");
                }
            },
            [](int dir) { ChangeLocation(dir); },
            [] { return true; } });

        rows.push_back({ "Open Save Folder",
            [] { return "Opens " + U8(Config::UserPath) + " in File Explorer."; },
            [] { return std::string(); },
            [](int) { OpenFolder(); },
            [] { return true; }, true });
        return rows;
    }

    std::vector<Row> g_settingsRows;

    // --- pages (Step 33: the same window is the settings window, the installer and the uninstaller) ----
    struct Page
    {
        std::string header = "Settings";
        std::vector<Row>* rows = nullptr;
        std::string message;               // text in the panel when there are no rows
        bool showProgress = false;         // progress bar (g_progress, g_progressText)
        std::vector<std::string> buttons;  // 0..2 buttons at the bottom
        std::vector<std::string> buttonHelp;
        std::vector<std::function<void()>> actions;
        int cancelButton = -1;             // Esc / Circle / window close
        int selected = 0;
    };
    Page g_page;
    std::optional<Page> g_nextPage;        // applied at the start of the next frame (actions may set it)
    std::mutex g_pageMutex;
    std::atomic<float> g_progress{ 0 };
    std::string g_progressText;            // g_pageMutex
    std::atomic<bool> g_busy{ false };     // installing / uninstalling: the window cannot be closed
    std::atomic<int> g_padCount{ 0 };      // Step 39: controllers seen by the window
    std::function<void()> g_onFrame;       // Step 39: called every frame by the window (main thread)
    std::vector<Row> g_noRows;

    void SetPage(Page p)
    {
        std::lock_guard lock(g_pageMutex);
        g_nextPage = std::move(p);
    }

    std::vector<Row>& Rows() { return g_page.rows ? *g_page.rows : g_noRows; }
    int ButtonCount() { return int(g_page.buttons.size()); }
    int FirstButton() { return int(Rows().size()); }
    int ItemCount() { return FirstButton() + ButtonCount(); }

    bool Enabled(int i) { return i >= FirstButton() || Rows()[i].enabled(); }

    void Move(int dir)
    {
        const int n = ItemCount();
        for (int k = 0; k < n; k++)
        {
            g_selected = Cycle(g_selected + dir, n, 0);
            if (Enabled(g_selected))
                break;
        }
    }

    void Activate(int item, int dir)
    {
        if (item >= FirstButton())
        {
            const int b = item - FirstButton();
            if (b < ButtonCount() && g_page.actions[b])
                g_page.actions[b]();
            return;
        }
        if (item < 0 || !Enabled(item))
            return;
        Rows()[item].change(dir);
    }

    void Cancel()
    {
        if (g_busy)
            return;
        if (g_page.cancelButton >= 0)
            Activate(FirstButton() + g_page.cancelButton, +1);
        else
            g_quit = true;
    }

    void Left()
    {
        if (g_selected > FirstButton()) g_selected--;
        else if (g_selected < FirstButton() && !Rows()[g_selected].isButton) Activate(g_selected, -1);
    }

    void Right()
    {
        if (g_selected >= FirstButton() && g_selected + 1 < ItemCount()) g_selected++;
        else if (g_selected < FirstButton() && !Rows()[g_selected].isButton) Activate(g_selected, +1);
    }

    // --- drawing ---------------------------------------------------------------------------------
    struct Rect { ImVec2 p0, p1; bool Contains(ImVec2 p) const { return p.x >= p0.x && p.y >= p0.y && p.x < p1.x && p.y < p1.y; } };
    std::vector<Rect> g_itemRects;
    std::vector<Rect> g_leftArrows;

    void Arrow(ImDrawList* dl, ImVec2 c, float r, bool left, ImU32 col)
    {
        const float d = left ? -1.0f : 1.0f;
        dl->AddTriangleFilled(ImVec2(c.x + d * r, c.y), ImVec2(c.x - d * r * 0.6f, c.y - r), ImVec2(c.x - d * r * 0.6f, c.y + r), col);
    }

    void Button(ImDrawList* dl, const Rect& r, const char* text, bool selected, float u)
    {
        if (selected)
            UiStyle::Highlight(dl, r.p0, r.p1, u);
        else
        {
            dl->AddRectFilled(r.p0, r.p1, IM_COL32(30, 22, 15, 230), 2 * u);
            dl->AddRect(r.p0, r.p1, UiStyle::GoldDark, 2 * u, 0, 1.5f * u);
        }
        const ImVec2 ts = g_body->CalcTextSizeA(g_body->FontSize, FLT_MAX, 0, text);
        UiStyle::TextShadow(dl, g_body, g_body->FontSize, ImVec2((r.p0.x + r.p1.x - ts.x) * 0.5f, (r.p0.y + r.p1.y - ts.y) * 0.5f), selected ? IM_COL32(255, 244, 220, 255) : UiStyle::Text, text, u);
    }

    void Draw(ImDrawList* dl, float W, float H, float u, double now)
    {
        // background art (fades in once decoded) with a darker left side for the title
        dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(W, H), IM_COL32(26, 18, 12, 255), IM_COL32(18, 12, 8, 255), IM_COL32(8, 6, 4, 255), IM_COL32(12, 8, 6, 255));
        if (g_bgTexture)
        {
            const float a = std::clamp(float(now - g_bgShownAt) / 0.6f, 0.0f, 1.0f);
            dl->AddImage(ImTextureID(g_bgTexture), ImVec2(0, 0), ImVec2(W, H), ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, int(255 * a)));
        }
        if (!g_bgTexture)
            DrawEmbers(dl, W, H, u, now);
        dl->AddRectFilledMultiColor(ImVec2(0, H * 0.45f), ImVec2(W, H), IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 200), IM_COL32(0, 0, 0, 200));
        dl->AddRectFilledMultiColor(ImVec2(0, 0), ImVec2(W * 0.6f, H), IM_COL32(0, 0, 0, 120), IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 0), IM_COL32(0, 0, 0, 120));

        // title (the cover picture has its own)
        if (g_hasCover && g_bgTexture)
        {
            const char* sub = "RECOMPILED";
            const float left = W - 560 * u;
            const ImVec2 ss = g_title->CalcTextSizeA(g_title->FontSize, FLT_MAX, 0, sub);
            UiStyle::TextShadow(dl, g_title, g_title->FontSize, ImVec2((left - ss.x) * 0.5f, H - 52 * u - ss.y), UiStyle::Title, sub, u * 1.5f);
            const char* credit = "XBOX 360 Recomp by r/evillurkz";
            const float cs = g_small->FontSize * 0.85f;
            const ImVec2 cz = g_small->CalcTextSizeA(cs, FLT_MAX, 0, credit);
            UiStyle::TextShadow(dl, g_small, cs, ImVec2((left - cz.x) * 0.5f, H - 30 * u - cz.y), IM_COL32(214, 196, 160, 230), credit, u);
        }
        else
        {
            const char* title = "TORCHLIGHT";
            float fs = g_big->FontSize;
            ImVec2 ts = g_big->CalcTextSizeA(fs, FLT_MAX, 0, title);
            const float room = W - 560 * u - 56 * u - 50 * u; // left of the panel
            if (ts.x > room)
            {
                fs *= room / ts.x;
                ts = g_big->CalcTextSizeA(fs, FLT_MAX, 0, title);
            }
            const float x = 56 * u, y = H - 150 * u - ts.y;
            UiStyle::TextShadow(dl, g_big, fs, ImVec2(x, y), UiStyle::Title, title, u * 2);
            const char* sub = "RECOMPILED";
            const ImVec2 ss = g_title->CalcTextSizeA(g_title->FontSize, FLT_MAX, 0, sub);
            UiStyle::TextShadow(dl, g_title, g_title->FontSize, ImVec2(x + (ts.x - ss.x) * 0.5f, y + ts.y - 6 * u), UiStyle::Gold, sub, u);
            const char* credit = "XBOX 360 Recomp by r/evillurkz";
            const float cs = g_small->FontSize * 0.85f;
            const ImVec2 cz = g_small->CalcTextSizeA(cs, FLT_MAX, 0, credit);
            dl->AddText(g_small, cs, ImVec2(x, H - 30 * u - cz.y), IM_COL32(214, 196, 160, 200), credit);
        }

        // panel
        const ImVec2 p0(W - 560 * u, 30 * u), p1(W - 36 * u, H - 30 * u);
        UiStyle::Panel(dl, p0, p1, u, 0.94f);
        {
            const char* head = g_page.header.c_str();
            const ImVec2 ts = g_title->CalcTextSizeA(g_title->FontSize, FLT_MAX, 0, head);
            UiStyle::TextShadow(dl, g_title, g_title->FontSize, ImVec2((p0.x + p1.x - ts.x) * 0.5f, p0.y + 22 * u), UiStyle::Title, head, u);
            const float ly = p0.y + 32 * u + ts.y;
            dl->AddLine(ImVec2(p0.x + 40 * u, ly), ImVec2(p1.x - 40 * u, ly), UiStyle::GoldDark, 1.5f * u);
        }

        const float x0 = p0.x + 30 * u, x1 = p1.x - 30 * u;
        const float rowH = 40 * u;
        float y = p0.y + 104 * u;
        g_itemRects.assign(ItemCount(), Rect{});
        g_leftArrows.assign(Rows().size(), Rect{});
        auto& rows = Rows();
        for (int i = 0; i < int(rows.size()); i++, y += rowH)
        {
            const Rect r{ ImVec2(x0, y), ImVec2(x1, y + rowH - 4 * u) };
            g_itemRects[i] = r;
            const bool enabled = Enabled(i);
            if (i == g_selected)
                UiStyle::Highlight(dl, r.p0, r.p1, u);
            const float fs = g_body->FontSize;
            const float ty = (r.p0.y + r.p1.y - fs) * 0.5f;
            UiStyle::TextShadow(dl, g_body, fs, ImVec2(x0 + 14 * u, ty), enabled ? UiStyle::Text : UiStyle::TextDim, rows[i].label, u);
            if (rows[i].isButton)
                continue;
            const std::string v = rows[i].value();
            const ImVec2 vs = g_body->CalcTextSizeA(fs, FLT_MAX, 0, v.c_str());
            const float ar = 7 * u, cy = (r.p0.y + r.p1.y) * 0.5f;
            const float right = x1 - 16 * u;
            const float vx = rows[i].noArrows ? right - vs.x : right - 2 * ar - 10 * u - vs.x;
            const ImU32 vc = enabled ? UiStyle::Value : UiStyle::TextDim;
            UiStyle::TextShadow(dl, g_body, fs, ImVec2(vx, ty), vc, v.c_str(), u);
            if (enabled && !rows[i].noArrows)
            {
                Arrow(dl, ImVec2(vx - 10 * u - ar, cy), ar, true, vc);
                Arrow(dl, ImVec2(right - ar, cy), ar, false, vc);
                g_leftArrows[i] = Rect{ ImVec2(vx - 20 * u - 2 * ar, r.p0.y), ImVec2(vx, r.p1.y) };
            }
        }

        if (!rows.empty())
        {
            // help text of the selected row / button
            y += 8 * u;
            std::string help;
            if (g_selected < int(rows.size()))
                help = rows[g_selected].help();
            else if (g_selected - FirstButton() < int(g_page.buttonHelp.size()))
                help = g_page.buttonHelp[g_selected - FirstButton()];
            dl->AddText(g_small, g_small->FontSize, ImVec2(x0 + 6 * u, y), UiStyle::Help, help.c_str(), nullptr, x1 - x0 - 12 * u);
        }
        else
        {
            dl->AddText(g_body, g_body->FontSize, ImVec2(x0 + 6 * u, y), UiStyle::Text, g_page.message.c_str(), nullptr, x1 - x0 - 12 * u);
            if (g_page.showProgress)
            {
                const ImVec2 m = g_body->CalcTextSizeA(g_body->FontSize, FLT_MAX, x1 - x0 - 12 * u, g_page.message.c_str());
                const float by0 = y + m.y + 30 * u, by1 = by0 + 30 * u;
                const float p = std::clamp(g_progress.load(), 0.0f, 1.0f);
                dl->AddRectFilled(ImVec2(x0, by0), ImVec2(x1, by1), IM_COL32(20, 14, 10, 255), 3 * u);
                if (p > 0)
                    dl->AddRectFilledMultiColor(ImVec2(x0, by0), ImVec2(x0 + (x1 - x0) * p, by1), IM_COL32(150, 40, 16, 255), IM_COL32(220, 110, 30, 255), IM_COL32(200, 90, 24, 255), IM_COL32(120, 26, 10, 255));
                dl->AddRect(ImVec2(x0, by0), ImVec2(x1, by1), UiStyle::Gold, 3 * u, 0, 1.5f * u);
                std::string text;
                {
                    std::lock_guard lock(g_pageMutex);
                    text = fmt::format("{}%   {}", int(p * 100 + 0.5f), g_progressText);
                }
                dl->AddText(g_small, g_small->FontSize, ImVec2(x0 + 4 * u, by1 + 10 * u), UiStyle::Help, text.c_str(), nullptr, x1 - x0 - 8 * u);
            }
        }

        // status line + buttons
        const float by = p1.y - 34 * u - 50 * u;
        const float age = float(now - g_statusTime);
        if (age < 5.0f && !g_status.empty())
        {
            const int a = int(255 * std::clamp(5.0f - age, 0.0f, 1.0f));
            const ImVec2 ss = g_small->CalcTextSizeA(g_small->FontSize, FLT_MAX, 0, g_status.c_str());
            dl->AddText(g_small, g_small->FontSize, ImVec2((x0 + x1 - ss.x) * 0.5f, by - 8 * u - ss.y), (UiStyle::Status & 0x00FFFFFF) | (ImU32(a) << 24), g_status.c_str());
        }
        const int n = ButtonCount();
        const float gap = 16 * u, bw = n > 0 ? (x1 - x0 - gap * (n - 1)) / n : 0;
        for (int b = 0; b < n; b++)
        {
            const float bx = x0 + b * (bw + gap);
            g_itemRects[FirstButton() + b] = Rect{ ImVec2(bx, by), ImVec2(bx + bw, by + 50 * u) };
            Button(dl, g_itemRects[FirstButton() + b], g_page.buttons[b].c_str(), g_selected == FirstButton() + b, u);
        }
    }

    void BuildFonts(float u, const std::filesystem::path& zip)
    {
        g_bodyFont.clear();
        g_titleFont.clear();
        PcOverrides::ReadZipEntry(zip, "media/UI/BRLNSDB.TTF", g_bodyFont);
        PcOverrides::ReadZipEntry(zip, "media/UI/Torchlight Regular.ttf", g_titleFont);
#ifdef _WIN32
        // Step 36: before the game is imported there are no game fonts: Windows fonts instead
        if (g_bodyFont.empty() || g_titleFont.empty())
        {
            wchar_t win[MAX_PATH] = {};
            GetWindowsDirectoryW(win, MAX_PATH);
            auto read = [&](const wchar_t* name, std::vector<uint8_t>& out)
            {
                std::ifstream f(std::filesystem::path(win) / "Fonts" / name, std::ios::binary);
                if (f) out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
            };
            if (g_bodyFont.empty()) read(L"segoeuib.ttf", g_bodyFont);
            if (g_titleFont.empty()) read(L"georgiab.ttf", g_titleFont);
        }
#endif
        ImGuiIO& io = ImGui::GetIO();
        ImFontConfig cfg;
        cfg.FontDataOwnedByAtlas = false;
        cfg.OversampleH = 2;
        auto add = [&](std::vector<uint8_t>& data, float size) -> ImFont*
        {
            if (data.empty())
            {
                ImFontConfig d;
                d.SizePixels = size;
                return io.Fonts->AddFontDefault(&d);
            }
            return io.Fonts->AddFontFromMemoryTTF(data.data(), int(data.size()), size, &cfg);
        };
        auto& titleData = g_titleFont.empty() ? g_bodyFont : g_titleFont;
        g_body = add(g_bodyFont, std::round(24 * u));
        g_small = add(g_bodyFont, std::round(18 * u));
        g_title = add(titleData, std::round(44 * u));
        g_big = add(titleData, std::round(104 * u));
    }

    void SaveShot(const std::string& file)
    {
        int w = 0, h = 0;
        SDL_GetRendererOutputSize(g_renderer, &w, &h);
        SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ARGB8888);
        if (s && SDL_RenderReadPixels(g_renderer, nullptr, SDL_PIXELFORMAT_ARGB8888, s->pixels, s->pitch) == 0)
        {
            SDL_SaveBMP(s, file.c_str());
            LOGFN("[settings] screenshot {}", file);
        }
        if (s) SDL_FreeSurface(s);
    }

    // --- the window ------------------------------------------------------------------------------
    struct TestOptions
    {
        bool hidden = false;
        std::vector<std::string> keys;
        std::string shot;
        std::string dir; // installer: install folder (no folder dialog in tests)
        bool Active() const { return hidden || !keys.empty() || !shot.empty(); }
    };

    TestOptions ParseTestOptions(int argc, char* argv[])
    {
        // test options (never used by Settings.exe / Setup): hidden window, scripted keys, a screenshot at the end
        TestOptions t;
        for (int i = 1; i < argc; i++)
        {
            const std::string_view a = argv[i];
            if (a == "--hidden") t.hidden = true;
            else if (a == "--test-keys" && i + 1 < argc)
            {
                std::istringstream in(argv[++i]);
                for (std::string k; in >> k;) t.keys.push_back(k);
            }
            else if (a == "--test-shot" && i + 1 < argc) t.shot = argv[++i];
            else if (a == "--test-dir" && i + 1 < argc) t.dir = argv[++i];
        }
        g_testRun = t.Active();
        return t;
    }

    void StartExe(const std::filesystem::path& exe, const std::wstring& args = {})
    {
#ifdef _WIN32
        const std::wstring path = exe.wstring();
        std::wstring cmd = L"\"" + path + L"\"" + (args.empty() ? L"" : L" " + args);
        STARTUPINFOW si{ sizeof(si) };
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(path.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, exe.parent_path().wstring().c_str(), &si, &pi))
        {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            LOGFN("[settings] started {}", U8(exe));
        }
        else
            LOGFN_ERROR("[settings] could not start {} ({})", U8(exe), GetLastError());
#endif
    }

    // Opens the window, runs it until g_quit, closes it. The first page must be set (SetPage) before.
    int RunWindow(const char* title, const TestOptions& test)
    {
        SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
        SDL_SetHint(SDL_HINT_RENDER_DRIVER, "direct3d11");
        SDL_SetMainReady();
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | (test.Active() ? 0 : SDL_INIT_GAMECONTROLLER)) != 0)
        {
            LOGFN_ERROR("[settings] SDL_Init failed: {}", SDL_GetError());
            return 1;
        }
        // window: 1280x720 scaled with the Windows scaling, at most 70% of the usable screen
        float dpi = 96.0f;
#ifdef _WIN32
        dpi = float(GetDpiForSystem()); // the Windows scaling (SDL reports the physical DPI)
#endif
        SDL_Rect usable{ 0, 0, 1920, 1080 };
        SDL_GetDisplayUsableBounds(0, &usable);
        float scale = std::max(1.0f, dpi / 96.0f);
        scale = std::min({ scale, usable.w * 0.7f / 1280.0f, usable.h * 0.7f / 720.0f }); // e.g. 4K at 300%: 70% of the screen
        const int W = int(1280 * scale), H = int(720 * scale);
        SDL_Window* window = SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, W, H, SDL_WINDOW_HIDDEN | SDL_WINDOW_ALLOW_HIGHDPI);
        if (!window)
        {
            LOGFN_ERROR("[settings] window failed: {}", SDL_GetError());
            return 1;
        }
        g_renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
        if (!g_renderer)
            g_renderer = SDL_CreateRenderer(window, -1, 0);
        if (!g_renderer)
        {
            LOGFN_ERROR("[settings] renderer failed: {}", SDL_GetError());
            return 1;
        }
        int ow = W, oh = H;
        SDL_GetRendererOutputSize(g_renderer, &ow, &oh);
        const float u = float(oh) / 720.0f;
        g_winW = ow;
        g_winH = oh;
        const auto artZip = Config::GamePath / "pak.zip";
        std::thread bgThread([ow, oh, artZip] { LoadBackground(ow, oh, artZip, { Config::GamePath / "hires", Config::UserPath / "hires" }); });

        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        BuildFonts(u, artZip);
        ImGui_ImplSDLRenderer2_Init(g_renderer);
        if (!test.hidden)
            SDL_ShowWindow(window);
        LOGFN("[settings] window '{}' {}x{} pixels (u = {:.2f}, dpi {}, usable {}x{})", title, ow, oh, u, dpi, usable.w, usable.h);

        std::vector<SDL_GameController*> pads;
        ImVec2 mouse(-1, -1);
        size_t keyIndex = 0;
        int frame = 0, shotFrame = -1;
        double stickRepeat = 0;
        int stickDir = 0;
        while (!g_quit)
        {
            {
                std::lock_guard lock(g_pageMutex);
                if (g_nextPage)
                {
                    g_page = std::move(*g_nextPage);
                    g_nextPage.reset();
                    g_selected = std::clamp(g_page.selected, 0, std::max(0, ItemCount() - 1));
                }
            }
            SDL_Event e;
            while (SDL_PollEvent(&e))
            {
                switch (e.type)
                {
                case SDL_QUIT: Cancel(); break;
                case SDL_KEYDOWN:
                    switch (e.key.keysym.sym)
                    {
                    case SDLK_UP: Move(-1); break;
                    case SDLK_DOWN: case SDLK_TAB: Move(+1); break;
                    case SDLK_LEFT: Left(); break;
                    case SDLK_RIGHT: Right(); break;
                    case SDLK_RETURN: case SDLK_SPACE: case SDLK_KP_ENTER: Activate(g_selected, +1); break;
                    case SDLK_ESCAPE: Cancel(); break;
                    }
                    break;
                case SDL_MOUSEMOTION:
                    mouse = ImVec2(float(e.motion.x), float(e.motion.y));
                    for (int i = 0; i < int(g_itemRects.size()); i++)
                        if (g_itemRects[i].Contains(mouse) && Enabled(i))
                            g_selected = i;
                    break;
                case SDL_MOUSEBUTTONDOWN:
                    if (e.button.button == SDL_BUTTON_LEFT || e.button.button == SDL_BUTTON_RIGHT)
                    {
                        mouse = ImVec2(float(e.button.x), float(e.button.y));
                        for (int i = 0; i < int(g_itemRects.size()); i++)
                            if (g_itemRects[i].Contains(mouse) && Enabled(i))
                            {
                                g_selected = i;
                                const bool left = e.button.button == SDL_BUTTON_RIGHT || (i < int(g_leftArrows.size()) && g_leftArrows[i].Contains(mouse));
                                Activate(i, left ? -1 : +1);
                                break;
                            }
                    }
                    break;
                case SDL_CONTROLLERDEVICEADDED:
                    if (SDL_GameController* c = SDL_GameControllerOpen(e.cdevice.which))
                    {
                        pads.push_back(c);
                        g_padCount = int(pads.size());
                    }
                    break;
                case SDL_CONTROLLERBUTTONDOWN:
                    switch (e.cbutton.button)
                    {
                    case SDL_CONTROLLER_BUTTON_DPAD_UP: Move(-1); break;
                    case SDL_CONTROLLER_BUTTON_DPAD_DOWN: Move(+1); break;
                    case SDL_CONTROLLER_BUTTON_DPAD_LEFT: Left(); break;
                    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: Right(); break;
                    case SDL_CONTROLLER_BUTTON_A: Activate(g_selected, +1); break;
                    case SDL_CONTROLLER_BUTTON_B: Cancel(); break;
                    case SDL_CONTROLLER_BUTTON_START: if (ButtonCount() > 0) Activate(FirstButton(), +1); break;
                    }
                    break;
                }
            }

            if (g_onFrame)
                g_onFrame();

            // left stick: up / down with repeat
            {
                int dir = 0;
                for (auto* c : pads)
                {
                    const int y = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY);
                    if (y < -20000) dir = -1;
                    else if (y > 20000) dir = +1;
                }
                const double t = Now();
                if (dir != 0 && (dir != stickDir || t >= stickRepeat))
                {
                    Move(dir);
                    stickRepeat = t + (dir != stickDir ? 0.35 : 0.12);
                }
                stickDir = dir;
            }

            // scripted test keys: one every 8 frames (not while installing), then a screenshot
            if (!test.keys.empty() && frame % 8 == 7 && keyIndex < test.keys.size() && !g_busy && !g_nextPage)
            {
                const std::string& k = test.keys[keyIndex++];
                if (k == "up") Move(-1);
                else if (k == "down") Move(+1);
                else if (k == "left") Left();
                else if (k == "right") Right();
                else if (k == "enter") Activate(g_selected, +1);
                else if (k == "esc") Cancel();
                else if (k == "wait") {}
                else if ((k.starts_with("click") || k.starts_with("lclick")) && !g_itemRects.empty())
                {
                    // a real mouse click through SDL: clickN = item N (its value / button), lclickN = its left arrow
                    const bool leftArrow = k[0] == 'l';
                    const int item = std::clamp(atoi(k.c_str() + (leftArrow ? 6 : 5)), 0, int(g_itemRects.size()) - 1);
                    const Rect& r = leftArrow && item < int(g_leftArrows.size()) ? g_leftArrows[item] : g_itemRects[item];
                    SDL_Event c{};
                    c.type = SDL_MOUSEBUTTONDOWN;
                    c.button.button = SDL_BUTTON_LEFT;
                    c.button.x = int(leftArrow ? (r.p0.x + r.p1.x) * 0.5f : r.p1.x - 40 * u);
                    c.button.y = int((r.p0.y + r.p1.y) * 0.5f);
                    SDL_PushEvent(&c);
                }
                LOGFN("[settings] test key {} -> item {}", k, g_selected);
            }
            {
                std::lock_guard lock(g_bgMutex);
                if (g_fontReload)
                {
                    // Step 38: the game fonts became available (imported game)
                    io.Fonts->Clear();
                    BuildFonts(u, *g_fontReload);
                    ImGui_ImplSDLRenderer2_DestroyFontsTexture();
                    g_fontReload.reset();
                }
            }
            if (std::unique_lock lock(g_bgMutex); g_bgPending)
            {
                g_bgPending = false;
                const bool first = g_bgTexture == nullptr;
                if (g_bgTexture)
                    SDL_DestroyTexture(g_bgTexture);
                g_bgTexture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, g_bgW, g_bgH);
                if (g_bgTexture)
                    SDL_UpdateTexture(g_bgTexture, nullptr, g_bgPixels.data(), g_bgW * 4);
                if (first)
                    g_bgShownAt = Now();
                LOGFN("[settings] background art shown ({:.2f} s after start)", g_bgShownAt);
            }

            io.DisplaySize = ImVec2(float(ow), float(oh));
            io.DeltaTime = 1.0f / 60.0f;
            ImGui_ImplSDLRenderer2_NewFrame();
            ImGui::NewFrame();
            Draw(ImGui::GetBackgroundDrawList(), float(ow), float(oh), u, Now());
            ImGui::Render();
            SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 255);
            SDL_RenderClear(g_renderer);
            ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), g_renderer);
            if (!test.shot.empty() && shotFrame < 0 && keyIndex >= test.keys.size() && !g_busy && !g_nextPage && g_bgDone && (!g_bgReady || (g_bgTexture && Now() - g_bgShownAt > 0.8)))
                shotFrame = frame + 2;
            if (frame == shotFrame)
            {
                SaveShot(test.shot);
                g_quit = true;
            }
            SDL_RenderPresent(g_renderer);
            if (test.hidden)
                SDL_Delay(16); // a hidden window has no vsync
            frame++;
            if (test.Active() && frame > 60 * 60 && !g_busy)
            {
                LOGN_WARNING("[settings] test run timed out");
                g_quit = true;
            }
        }

        bgThread.join();
        ImGui_ImplSDLRenderer2_Shutdown();
        ImGui::DestroyContext();
        for (auto* c : pads)
            SDL_GameControllerClose(c);
        if (g_bgTexture) SDL_DestroyTexture(g_bgTexture);
        SDL_DestroyRenderer(g_renderer);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 0;
    }

    // --- Step 33: installer / uninstaller helpers ------------------------------------------------
    const char* kSetupMagic = "TLSETUP1";
    const wchar_t* kUninstallKeyName = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\TorchlightRecompiled";
    // the files a setup installs (and the uninstaller removes); UserData is never part of it
    const char* kInstalledFiles[] = { "TorchlightRecomp.exe", "Settings.exe", "dxcompiler.dll", "Torchlight.pak", "README.txt" };

    std::wstring Env(const wchar_t* name)
    {
        const wchar_t* v = _wgetenv(name);
        return v && *v ? std::wstring(v) : std::wstring();
    }

    // Tests: TL_TEST_UNINSTALL_KEY / TL_TEST_DESKTOP / TL_TEST_STARTMENU redirect what the installer writes;
    // a test run without them writes no shortcuts and no registry entry at all.
    std::wstring UninstallKey()
    {
        const std::wstring t = Env(L"TL_TEST_UNINSTALL_KEY");
        return !t.empty() ? t : g_testRun ? std::wstring() : std::wstring(kUninstallKeyName);
    }

    std::filesystem::path ShortcutFolder(bool desktop)
    {
        const std::wstring t = Env(desktop ? L"TL_TEST_DESKTOP" : L"TL_TEST_STARTMENU");
        if (!t.empty())
            return t;
        if (g_testRun)
            return {};
        PWSTR p = nullptr;
        std::filesystem::path result;
        if (SUCCEEDED(SHGetKnownFolderPath(desktop ? FOLDERID_Desktop : FOLDERID_Programs, 0, nullptr, &p)) && p)
            result = p;
        CoTaskMemFree(p);
        return result;
    }

    bool MakeShortcut(const std::filesystem::path& lnk, const std::filesystem::path& target, const wchar_t* description)
    {
        IShellLinkW* link = nullptr;
        if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void**)&link)))
            return false;
        link->SetPath(target.wstring().c_str());
        link->SetWorkingDirectory(target.parent_path().wstring().c_str());
        link->SetDescription(description);
        link->SetIconLocation(target.wstring().c_str(), 0);
        IPersistFile* file = nullptr;
        bool ok = SUCCEEDED(link->QueryInterface(IID_IPersistFile, (void**)&file));
        if (ok)
        {
            std::error_code ec;
            std::filesystem::create_directories(lnk.parent_path(), ec);
            ok = SUCCEEDED(file->Save(lnk.wstring().c_str(), TRUE));
            file->Release();
        }
        link->Release();
        return ok;
    }

    std::wstring RegString(const std::wstring& key, const wchar_t* value)
    {
        wchar_t text[1024] = {};
        DWORD size = sizeof(text);
        if (key.empty() || RegGetValueW(HKEY_CURRENT_USER, key.c_str(), value, RRF_RT_REG_SZ, nullptr, text, &size) != ERROR_SUCCESS)
            return {};
        return text;
    }

    void RegSet(HKEY k, const wchar_t* name, const std::wstring& v)
    {
        RegSetValueExW(k, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()), DWORD((v.size() + 1) * sizeof(wchar_t)));
    }

    void RegSetDword(HKEY k, const wchar_t* name, DWORD v)
    {
        RegSetValueExW(k, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v));
    }

    std::string ShortPath(const std::filesystem::path& p, size_t max = 30)
    {
        const std::string s = U8(p);
        return s.size() <= max ? s : "..." + s.substr(s.size() - (max - 3));
    }

    std::string GbText(uint64_t bytes) { return fmt::format("{:.1f} GB", double(bytes) / (1024.0 * 1024.0 * 1024.0)); }

    std::filesystem::path BrowseFolder(const std::filesystem::path& start)
    {
        std::filesystem::path result;
        IFileOpenDialog* dlg = nullptr;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))))
            return result;
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        dlg->SetTitle(L"Choose where to install Torchlight Recompiled");
        std::error_code ec;
        auto existing = start;
        while (!existing.empty() && !std::filesystem::exists(existing, ec) && existing != existing.parent_path())
            existing = existing.parent_path();
        IShellItem* folder = nullptr;
        if (!existing.empty() && SUCCEEDED(SHCreateItemFromParsingName(existing.wstring().c_str(), nullptr, IID_PPV_ARGS(&folder))))
        {
            dlg->SetFolder(folder);
            folder->Release();
        }
        if (SUCCEEDED(dlg->Show(nullptr)))
        {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item)))
            {
                PWSTR p = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p)
                    result = p;
                CoTaskMemFree(p);
                item->Release();
            }
        }
        dlg->Release();
        return result;
    }

    // --- Step 33: installer state ------------------------------------------------------------------
    std::filesystem::path g_setupFile;
    std::vector<Launcher::SetupFile> g_setupFiles;
    std::filesystem::path g_installDir;
    bool g_desktopShortcut = true;
    bool g_startMenuShortcut = true;
    Config::DataLocation g_setupLocation = Config::DataLocation::GameFolder; // Step 35
    std::vector<Row> g_setupRows;
    std::thread g_worker;

    uint64_t PayloadSize()
    {
        uint64_t n = 0;
        for (auto& f : g_setupFiles) n += f.size;
        return n;
    }

    std::string FreeSpaceText(const std::filesystem::path& dir)
    {
        std::error_code ec;
        auto existing = dir;
        while (!existing.empty() && !std::filesystem::exists(existing, ec) && existing != existing.parent_path())
            existing = existing.parent_path();
        const auto space = std::filesystem::space(existing, ec);
        return ec ? std::string() : fmt::format(" {} free on this drive.", GbText(space.available));
    }

    void ShowSetupOptions();

    void ShowError(const std::string& text, bool retry)
    {
        Page p;
        p.header = "Setup";
        p.message = text;
        if (retry)
        {
            p.buttons = { "Back", "Close" };
            p.actions = { [] { ShowSetupOptions(); }, [] { g_quit = true; } };
            p.cancelButton = 1;
        }
        else
        {
            p.buttons = { "Close" };
            p.actions = { [] { g_quit = true; } };
            p.cancelButton = 0;
        }
        SetPage(std::move(p));
    }

    void InstallWorker()
    {
        namespace fs = std::filesystem;
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const fs::path dir = g_installDir;
        std::error_code ec;
        std::string error;
        LOGFN("[setup] installing to {}", U8(dir));
        fs::create_directories(dir, ec);
        if (ec || !fs::is_directory(dir, ec))
            error = "Could not create the folder " + U8(dir) + ". Choose another folder.";

        // copy the files out of the setup exe (each one as .tmp first, so a failed copy leaves no broken file)
        const uint64_t total = std::max<uint64_t>(1, PayloadSize());
        uint64_t done = 0;
        int lastPercent = -5;
        FILE* in = error.empty() ? _wfopen(g_setupFile.wstring().c_str(), L"rb") : nullptr;
        if (error.empty() && !in)
            error = "Could not read the setup file.";
        std::vector<uint8_t> buffer(4 << 20);
        for (const auto& f : g_setupFiles)
        {
            if (!error.empty())
                break;
            {
                std::lock_guard lock(g_pageMutex);
                g_progressText = f.name;
            }
            const fs::path dst = dir / fs::u8path(f.name);
            const fs::path tmp = fs::path(dst).concat(L".tmp");
            FILE* out = _wfopen(tmp.wstring().c_str(), L"wb");
            if (!out || _fseeki64(in, int64_t(f.offset), SEEK_SET) != 0)
            {
                error = "Could not write " + U8(dst) + ".";
                if (out) fclose(out);
                break;
            }
            uint64_t left = f.size;
            while (left > 0)
            {
                const size_t n = size_t(std::min<uint64_t>(left, buffer.size()));
                if (fread(buffer.data(), 1, n, in) != n || fwrite(buffer.data(), 1, n, out) != n)
                {
                    error = "Could not write " + U8(dst) + " (is the disk full?).";
                    break;
                }
                left -= n;
                done += n;
                g_progress = float(double(done) / double(total));
                const int percent = int(done * 100 / total);
                if (percent >= lastPercent + 5)
                {
                    lastPercent = percent - percent % 5;
                    LOGFN("[setup] {}%", lastPercent);
                }
            }
            fclose(out);
            if (error.empty())
            {
                fs::rename(tmp, dst, ec);
                if (ec)
                {
                    fs::remove(tmp, ec);
                    error = "Could not replace " + U8(dst) + ". Close the game and Settings if they are running, then try again.";
                }
            }
            else
                fs::remove(tmp, ec);
        }
        if (in)
            fclose(in);

        if (error.empty())
        {
            const fs::path game = dir / "TorchlightRecomp.exe";
            if (g_desktopShortcut)
                if (const fs::path d = ShortcutFolder(true); !d.empty())
                    LOGFN("[setup] desktop shortcut: {}", MakeShortcut(d / "Torchlight Recompiled.lnk", game, L"Play Torchlight Recompiled") ? "ok" : "failed");
            if (g_startMenuShortcut)
                if (const fs::path m = ShortcutFolder(false); !m.empty())
                {
                    MakeShortcut(m / "Torchlight Recompiled" / "Torchlight Recompiled.lnk", game, L"Play Torchlight Recompiled");
                    MakeShortcut(m / "Torchlight Recompiled" / "Torchlight Recompiled Settings.lnk", dir / "Settings.exe", L"Torchlight Recompiled settings");
                    LOGN("[setup] Start Menu shortcuts written");
                }
            // Step 35: portable install: no Windows "Installed apps" entry. The chosen save location is
            // remembered (an earlier install's saves are moved there).
            const auto oldLocation = Config::GetDataLocation();
            if (oldLocation != g_setupLocation)
            {
                const fs::path from = Config::DataFolder(dir, oldLocation), to = Config::DataFolder(dir, g_setupLocation);
                if (fs::exists(from / "config" / "settings.dat", ec))
                    LOGFN("[setup] saves moved from {} to {}: {} files", U8(from), U8(to), Config::MoveUserData(from, to));
            }
            if (g_setupLocation == Config::DataLocation::GameFolder)
                Config::ClearDataLocation(); // the default
            else
                Config::SetDataLocation(g_setupLocation);
            LOGFN("[setup] save location {}", U8(Config::DataFolder(dir, g_setupLocation)));
        }        CoUninitialize();

        if (!error.empty())
        {
            LOGFN_ERROR("[setup] {}", error);
            ShowError(error, true);
        }
        else
        {
            LOGN("[setup] done");
            Page p;
            p.header = "Installed";
            p.message = "Torchlight Recompiled is installed in " + U8(dir) + ".\n\nYour saves will be kept in " + U8(Config::DataFolder(dir, g_setupLocation)) + ". You can change that in Settings.";
            p.buttons = { "Play", "Close" };
            p.actions = {
                [] { if (g_testRun) LOGN("[setup] test run: the game is not started"); else StartExe(g_installDir / "TorchlightRecomp.exe"); g_quit = true; },
                [] { g_quit = true; } };
            p.cancelButton = 1;
            SetPage(std::move(p));
        }
        g_busy = false;
    }

    void StartInstall()
    {
        if (g_worker.joinable())
            g_worker.join();
        Page p;
        p.header = "Installing";
        p.message = "Installing Torchlight Recompiled in " + U8(g_installDir) + "...";
        p.showProgress = true;
        SetPage(std::move(p));
        g_progress = 0;
        g_busy = true;
        g_worker = std::thread(InstallWorker);
    }

    void ShowSetupOptions()
    {
        g_setupRows.clear();
        g_setupRows.push_back({ "Install To",
            [] { return "Torchlight Recompiled will be installed in " + U8(g_installDir) + ". Needs " + GbText(PayloadSize()) + "." + FreeSpaceText(g_installDir) + " Press to choose another folder."; },
            [] { return ShortPath(g_installDir, 26); },
            [](int) {
                if (g_testRun) { SetStatus("(test run: no folder dialog)"); return; }
                if (auto p = BrowseFolder(g_installDir); !p.empty())
                    g_installDir = p.filename() == "Torchlight Recompiled" ? p : p / "Torchlight Recompiled";
            },
            [] { return true; } });
        g_setupRows.back().noArrows = true;
        g_setupRows.push_back({ "Save Location",
            [] { return "Your saves, settings and logs will be kept in " + U8(Config::DataFolder(g_installDir, g_setupLocation)) + ". You can change this later in Settings."; },
            [] {
                switch (g_setupLocation)
                {
                case Config::DataLocation::Documents: return std::string("Documents");
                case Config::DataLocation::AppData: return std::string("AppData");
                default: return std::string("Game Folder");
                }
            },
            [](int dir) { g_setupLocation = Config::DataLocation(Cycle(int(g_setupLocation), 3, dir)); },
            [] { return true; } });
        g_setupRows.push_back({ "Desktop Shortcut",
            [] { return std::string("Puts a Torchlight Recompiled shortcut on your desktop."); },
            [] { return std::string(g_desktopShortcut ? "Yes" : "No"); },
            [](int) { g_desktopShortcut = !g_desktopShortcut; },
            [] { return true; } });
        g_setupRows.push_back({ "Start Menu Shortcuts",
            [] { return std::string("Adds Torchlight Recompiled and its Settings to the Start Menu."); },
            [] { return std::string(g_startMenuShortcut ? "Yes" : "No"); },
            [](int) { g_startMenuShortcut = !g_startMenuShortcut; },
            [] { return true; } });
        Page p;
        p.header = "Setup";
        p.rows = &g_setupRows;
        p.buttons = { "Install", "Cancel" };
        p.buttonHelp = { "Copy Torchlight Recompiled into the folder. Nothing is registered in Windows: to remove it, delete the folder and the shortcuts.", "Close without installing." };
        p.actions = { [] { StartInstall(); }, [] { g_quit = true; } };
        p.cancelButton = 1;
        p.selected = 4; // Install
        SetPage(std::move(p));
    }

    // --- Step 33: uninstaller state ----------------------------------------------------------------
    std::filesystem::path g_uninstallDir;
    std::filesystem::path g_dataDir;
    bool g_deleteSaves = false;
    std::vector<Row> g_uninstallRows;

    void UninstallWorker()
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path dir = g_uninstallDir;
        LOGFN("[uninstall] removing {} (saves: {})", U8(dir), g_deleteSaves ? "deleted" : "kept");
        int failed = 0;
        for (int i = 0; i < int(std::size(kInstalledFiles)); i++)
        {
            g_progress = float(i) / float(std::size(kInstalledFiles));
            const fs::path f = dir / kInstalledFiles[i];
            if (fs::exists(f, ec) && !fs::remove(f, ec))
            {
                failed++;
                LOGFN_WARNING("[uninstall] could not remove {}", U8(f));
            }
        }
        if (g_deleteSaves && !g_dataDir.empty() && fs::exists(g_dataDir, ec))
        {
            fs::remove_all(g_dataDir, ec);
            LOGFN("[uninstall] saves folder {} removed{}", U8(g_dataDir), ec ? " (not completely)" : "");
        }
        fs::remove(dir, ec); // only when empty (UserData kept = folder kept)

        const std::wstring key = UninstallKey();
        const std::wstring shortcuts = RegString(key, L"Shortcuts");
        if (const fs::path d = ShortcutFolder(true); !d.empty() && shortcuts.find(L'd') != std::wstring::npos)
            fs::remove(d / "Torchlight Recompiled.lnk", ec);
        if (const fs::path m = ShortcutFolder(false); !m.empty() && shortcuts.find(L'm') != std::wstring::npos)
        {
            fs::remove(m / "Torchlight Recompiled" / "Torchlight Recompiled.lnk", ec);
            fs::remove(m / "Torchlight Recompiled" / "Torchlight Recompiled Settings.lnk", ec);
            fs::remove(m / "Torchlight Recompiled", ec);
        }
        if (!key.empty())
            RegDeleteTreeW(HKEY_CURRENT_USER, key.c_str());
        if (g_deleteSaves)
            Config::ClearDataLocation();
        g_progress = 1;

        Page p;
        p.header = "Removed";
        p.message = failed ? "Torchlight Recompiled was removed, but some files could not be deleted (is the game still running?)."
                           : "Torchlight Recompiled was removed.";
        if (!g_deleteSaves && !g_dataDir.empty() && fs::exists(g_dataDir, ec))
            p.message += "\n\nYour saves were kept in " + U8(g_dataDir) + ".";
        p.buttons = { "Close" };
        p.actions = { [] { g_quit = true; } };
        p.cancelButton = 0;
        SetPage(std::move(p));
        g_busy = false;
    }

    void ShowUninstallOptions()
    {
        g_uninstallRows.clear();
        g_uninstallRows.push_back({ "Delete My Saves",
            [] { return "Your saves, settings and logs are in " + U8(g_dataDir) + ". No keeps them, so you can install again later and continue."; },
            [] { return std::string(g_deleteSaves ? "Yes" : "No"); },
            [](int) { g_deleteSaves = !g_deleteSaves; },
            [] { return !g_dataDir.empty(); } });
        Page p;
        p.header = "Uninstall";
        p.rows = &g_uninstallRows;
        p.buttons = { "Uninstall", "Cancel" };
        p.buttonHelp = { "Remove Torchlight Recompiled from " + U8(g_uninstallDir) + ".", "Keep it installed." };
        p.actions = {
            [] {
                Page w;
                w.header = "Uninstalling";
                w.message = "Removing Torchlight Recompiled...";
                w.showProgress = true;
                SetPage(std::move(w));
                g_busy = true;
                if (g_worker.joinable()) g_worker.join();
                g_worker = std::thread(UninstallWorker);
            },
            [] { g_quit = true; } };
        p.cancelButton = 1;
        p.selected = 2; // Cancel
        SetPage(std::move(p));
    }
}

// --- Step 36: first start of the shareable build (the player's own game copy -> Torchlight.pak) ----------
namespace
{
    bool g_importFromSettings = false;
    std::atomic<bool> g_previewStarted{ false };
    void ShowImportWelcome();

    void ImportWorker(GameImport::Source source)
    {
        std::string error;
        const bool ok = GameImport::Run(g_exeRoot, source, [](float p, const std::string& text)
        {
            g_progress = p;
            std::lock_guard lock(g_pageMutex);
            g_progressText = text;
        }, error);
        Page p;
        if (ok)
        {
            // Step 38: the sharp art from the new pak
            if (FileSystem::MountPakAt(g_exeRoot / "Torchlight.pak", 0))
                RequestArt(g_exeRoot / "Torchlight.pak" / "pak.zip", { g_exeRoot / "Torchlight.pak" / "hires" });
            p.header = "Ready";
            p.message = "Torchlight is ready to play.\n\nThe files you put in the \"game\" folder are not needed any more; you can delete them.";
            p.buttons = { "Play", g_importFromSettings ? "Settings" : "Close" };
            p.actions = {
                [] { if (g_testRun) LOGN("[import] test run: the game is not started"); else StartExe(g_exeRoot / "TorchlightRecomp.exe"); g_quit = true; },
                [] { if (g_importFromSettings && !g_testRun) StartExe(g_exeRoot / "TorchlightRecomp.exe", L"--settings-app"); g_quit = true; } };
            p.cancelButton = 1;
        }
        else
        {
            LOGFN_ERROR("[import] {}", error);
            p.header = "Not Ready";
            p.message = error;
            p.buttons = { "Back", "Close" };
            p.actions = { [] { ShowImportWelcome(); }, [] { g_quit = true; } };
            p.cancelButton = 1;
        }
        SetPage(std::move(p));
        g_busy = false;
    }

    void ShowImportWelcome()
    {
        Page p;
        p.header = "Welcome";
        p.message = "This copy of Torchlight Recompiled does not include the game.\n\n"
                    "Put your own Torchlight (Xbox 360, Xbox Live Arcade) into the \"game\" folder, then press Continue. "
                    "That can be the game package from your console or from Xenia (the 58410A7E folder), or an unpacked game folder.\n\n"
                    "Game folder: " + U8(GameImport::InputFolder(g_exeRoot));
        p.buttons = { "Continue", "Open Folder" };
        p.actions = {
            [] {
                const auto source = GameImport::Find(g_exeRoot);
                if (source.kind == GameImport::SourceKind::None)
                {
                    SetStatus("No Torchlight game found in the \"game\" folder yet.");
                    return;
                }
                Page w;
                w.header = "Preparing";
                w.message = std::string("Preparing Torchlight from your game ") + (source.kind == GameImport::SourceKind::Package ? "package" : "folder") + ". This takes a minute or two.";
                if (!g_previewStarted.exchange(true))
                    std::thread([source] { if (auto zip = GameImport::PreviewZip(source); !zip.empty()) RequestArt(zip, {}); }).detach();
                w.showProgress = true;
                SetPage(std::move(w));
                g_progress = 0;
                g_busy = true;
                if (g_worker.joinable()) g_worker.join();
                g_worker = std::thread(ImportWorker, source);
            },
            [] {
                if (g_testRun) { SetStatus("(test run: File Explorer not opened)"); return; }
#ifdef _WIN32
                ShellExecuteW(nullptr, L"open", GameImport::InputFolder(g_exeRoot).wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#endif
            } };
        SetPage(std::move(p));
    }
}

int Launcher::RunImport(const std::filesystem::path& exeRoot, int argc, char* argv[], bool fromSettings)
{
    const TestOptions test = ParseTestOptions(argc, argv);
    g_exeRoot = exeRoot;
    g_importFromSettings = fromSettings;
    LOGFN("[import] first start in {}", U8(exeRoot));
    ShowImportWelcome();
    // Step 38: the game copy is already in the folder: show its art right away (unpacks only pak.zip)
    if (const auto source = GameImport::Find(exeRoot); source.kind != GameImport::SourceKind::None)
    {
        g_previewStarted = true;
        std::thread([source] {
            for (int i = 0; i < 100 && g_winW <= 0; i++) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if (auto zip = GameImport::PreviewZip(source); !zip.empty()) RequestArt(zip, {});
        }).detach();
    }
    const int result = RunWindow("Torchlight Recompiled", test);
    if (g_worker.joinable())
        g_worker.join();
    std::this_thread::sleep_for(std::chrono::milliseconds(200)); // a preview thread may still be reading
    GameImport::ClearPreview();
    os::logger::Flush();
    return result;
}
// --- Step 39: the game needs a controller ---------------------------------------------------------
bool Launcher::WaitForController(const std::filesystem::path& exeRoot, int argc, char* argv[])
{
    // a controller is already plugged in: nothing to show
    SDL_SetMainReady();
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) == 0)
    {
        int pads = 0;
        for (int i = 0; i < SDL_NumJoysticks(); i++)
            if (SDL_IsGameController(i))
                pads++;
        SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
        if (pads > 0 && !getenv("TL_TEST_NO_PAD")) // test: as if no controller was plugged in
            return true;
    }
    LOGN("[controller] no controller plugged in: asking for one");
    const TestOptions test = ParseTestOptions(argc, argv);
    g_exeRoot = exeRoot;
    if (std::error_code ec; std::filesystem::is_regular_file(Config::GamePath, ec))
        FileSystem::MountPakAt(Config::GamePath, 0); // art and fonts
    static bool play = false;
    play = false;
    Page p;
    p.header = "Controller";
    p.message = "Please plug in a controller to play.\n\nTorchlight Recompiled is played with a controller (PlayStation, Xbox or any other). "
                "The game starts by itself as soon as one is plugged in.";
    p.buttons = { "Continue", "Quit" };
    p.actions = {
        [] {
            if (g_padCount > 0) { play = true; g_quit = true; }
            else SetStatus("No controller found yet.");
        },
        [] { g_quit = true; } };
    p.cancelButton = 1;
    SetPage(std::move(p));
    g_onFrame = [] { if (g_padCount > 0) { LOGN("[controller] controller plugged in"); play = true; g_quit = true; } };
    RunWindow("Torchlight Recompiled", test);
    g_onFrame = nullptr;
    g_quit = false;
    g_padCount = 0;
    LOGFN("[controller] {}", play ? "starting the game" : "quit");
    return play;
}
// --- Step 41: Settings in the shareable build: "Reset to Shareable" ------------------------------------
namespace
{
    bool g_noSaveOnExit = false; // after a reset nothing may be written back
    void ShowSettingsPage();

    void DoResetToShareable()
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        // the Settings log lives in UserData: continue it in %TEMP%
        os::logger::Reopen(fs::temp_directory_path(ec) / "Torchlight Recompiled Settings.log");
        int failed = 0;
        auto remove = [&](const fs::path& p)
        {
            if (!fs::exists(p, ec))
                return;
            fs::remove_all(p, ec);
            if (ec) { failed++; LOGFN_WARNING("[reset] could not remove {}", U8(p)); }
            else LOGFN("[reset] removed {}", U8(p));
        };
        remove(g_exeRoot / "Torchlight.pak");
        remove(g_exeRoot / "Torchlight.pak.previous");
        remove(g_exeRoot / "UserData");
        const fs::path game = GameImport::InputFolder(g_exeRoot);
        for (auto& e : fs::directory_iterator(game, ec))
            if (e.path().filename() != "PUT YOUR GAME HERE.txt" && e.path().stem() != "cover") // Step 44: the cover picture stays
                remove(e.path());
        const fs::path data = Config::UserPath;
        const bool dataElsewhere = data != g_exeRoot / "UserData" && fs::exists(data, ec);
        g_noSaveOnExit = true;
        Page p;
        p.header = "Reset";
        p.message = failed ? "Some files could not be removed (is the game still running?). Close the game and try again."
                           : "This folder is shareable again: the game data, your saves and the game copy in the \"game\" folder are gone.";
        if (dataElsewhere)
            p.message += "\n\nYour saves in " + U8(data) + " were left there.";
        p.buttons = { "Close" };
        p.actions = { [] { g_quit = true; } };
        p.cancelButton = 0;
        SetPage(std::move(p));
    }

    void ShowResetConfirm()
    {
        Page p;
        p.header = "Reset";
        p.message = "Reset this folder to the shareable version?\n\n"
                    "This deletes Torchlight.pak, the UserData folder (your saves and settings) and your game copy in the \"game\" folder (the cover picture stays), "
                    "so the folder can be given to a friend. Your friend then adds their own game.";
        p.buttons = { "Reset", "Cancel" };
        p.actions = { [] { DoResetToShareable(); }, [] { ShowSettingsPage(); } };
        p.cancelButton = 1;
        p.selected = 1;
        SetPage(std::move(p));
    }

    void ShowSettingsPage()
    {
        Page p;
        p.header = "Settings";
        p.rows = &g_settingsRows;
        p.buttons = { "Play", "Close" };
        p.buttonHelp = { "Start the game.", "Close this window. Settings are saved automatically." };
        p.actions = { [] { g_play = true; g_quit = true; }, [] { g_quit = true; } };
        p.cancelButton = 1;
        SetPage(std::move(p));
    }
}

int Launcher::Run(const std::filesystem::path& exeRoot, int argc, char* argv[]){
    g_exeRoot = exeRoot;
    const TestOptions test = ParseTestOptions(argc, argv);

    LOGFN("[settings] Settings window, data folder {}", U8(Config::UserPath));
    FileSystem::Init(); // mounts Torchlight.pak (fonts, background art)
    g_location = Config::GetDataLocation();
    if (Config::DataFolder(exeRoot, g_location) != Config::UserPath)
        for (auto l : { Config::DataLocation::GameFolder, Config::DataLocation::Documents, Config::DataLocation::AppData })
            if (Config::DataFolder(exeRoot, l) == Config::UserPath)
                g_location = l; // e.g. the game folder could not be written and AppData is used

    if (SDL_InitSubSystem(SDL_INIT_VIDEO) == 0)
    {
        SDL_GetDesktopDisplayMode(0, &g_desktop);
        for (int i = 0, n = SDL_GetNumDisplayModes(0); i < n; i++)
        {
            SDL_DisplayMode m;
            if (SDL_GetDisplayMode(0, i, &m) == 0 && m.refresh_rate > 0 && std::find(g_refreshRates.begin(), g_refreshRates.end(), uint32_t(m.refresh_rate)) == g_refreshRates.end())
                g_refreshRates.push_back(uint32_t(m.refresh_rate));
        }
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
    }
    std::sort(g_refreshRates.begin(), g_refreshRates.end());
    g_resOptions = {
        { Config::ResolutionMode::Auto, 0, 0, "Auto" },
        { Config::ResolutionMode::Native, 0, 0, fmt::format("Native ({}x{})", g_desktop.w, g_desktop.h) },
        { Config::ResolutionMode::Fixed, 1280, 720, "1280x720 (720p)" },
        { Config::ResolutionMode::Fixed, 1920, 1080, "1920x1080 (1080p)" },
        { Config::ResolutionMode::Fixed, 2560, 1440, "2560x1440 (1440p)" },
        { Config::ResolutionMode::Fixed, 3840, 2160, "3840x2160 (4K)" } };
    if (Config::Resolution == Config::ResolutionMode::Custom)
        g_resOptions.push_back({ Config::ResolutionMode::Custom, 0, 0, fmt::format("Custom ({:.2f}x)", Config::ResolutionScaleX) });
    else if (Config::Resolution == Config::ResolutionMode::Fixed && ResIndex() < 0)
        g_resOptions.push_back({ Config::ResolutionMode::Fixed, Config::RenderWidth, Config::RenderHeight, fmt::format("{}x{}", Config::RenderWidth, Config::RenderHeight) });

    g_settingsRows = BuildRows();
    // Step 41: the shareable build (it has a "game" folder) can be made shareable again
    if (std::error_code ec; std::filesystem::is_directory(GameImport::InputFolder(exeRoot), ec))
        g_settingsRows.push_back({ "Reset to Shareable",
            [] { return std::string("Deletes the game data, your saves and your game copy from this folder, so you can give it to a friend."); },
            [] { return std::string(); },
            [](int) { ShowResetConfirm(); },
            [] { return true; }, true });
    ShowSettingsPage();

    const int result = RunWindow("Torchlight Recompiled Settings", test);
    if (!g_noSaveOnExit)
        Save();
    if (g_play && test.Active())
        LOGN("[settings] test run: the game is not started");
    else if (g_play)
        StartExe(exeRoot / "TorchlightRecomp.exe");
    os::logger::Flush();
    return result;
}

// --- Step 33: Setup exe = TorchlightRecomp.exe with the release files appended -------------------
// Layout: [exe][file 0][file 1]...[index][footer]. Index: u32 count, then per file u16 name length, name
// (UTF-8), u64 offset (from the start of the setup exe), u64 size. Footer (24 bytes): u64 index offset,
// u32 index size, u32 version (1), "TLSETUP1".
bool Launcher::FindSetupPayload(const std::filesystem::path& exe, std::vector<SetupFile>& files)
{
    files.clear();
    FILE* fp = _wfopen(exe.wstring().c_str(), L"rb");
    if (!fp)
        return false;
    uint8_t footer[24] = {};
    bool ok = _fseeki64(fp, -24, SEEK_END) == 0 && fread(footer, 1, 24, fp) == 24 && memcmp(footer + 16, kSetupMagic, 8) == 0;
    std::vector<uint8_t> index;
    if (ok)
    {
        uint64_t offset = 0;
        uint32_t size = 0;
        memcpy(&offset, footer, 8);
        memcpy(&size, footer + 8, 4);
        index.resize(size);
        ok = size >= 4 && size < (16u << 20) && _fseeki64(fp, int64_t(offset), SEEK_SET) == 0 && fread(index.data(), 1, size, fp) == size;
    }
    fclose(fp);
    if (!ok)
        return false;
    size_t p = 0;
    auto take = [&](void* dst, size_t n) { if (p + n > index.size()) return false; memcpy(dst, &index[p], n); p += n; return true; };
    uint32_t count = 0;
    take(&count, 4);
    for (uint32_t i = 0; i < count; i++)
    {
        uint16_t len = 0;
        SetupFile f;
        if (!take(&len, 2) || p + len > index.size())
            return false;
        f.name.assign(reinterpret_cast<const char*>(&index[p]), len);
        p += len;
        if (!take(&f.offset, 8) || !take(&f.size, 8))
            return false;
        files.push_back(std::move(f));
    }
    return !files.empty();
}

bool Launcher::MakeSetup(const std::filesystem::path& out, const std::filesystem::path& folder)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path self = os::process::GetExecutablePath();
    std::vector<std::pair<std::string, fs::path>> files;
    for (const char* name : kInstalledFiles)
    {
        const fs::path p = folder / name;
        if (!fs::is_regular_file(p, ec))
        {
            LOGFN_ERROR("[setup] {} missing", U8(p));
            printf("%s missing\n", U8(p).c_str());
            return false;
        }
        files.emplace_back(name, p);
    }
    uint64_t total = fs::file_size(self, ec);
    for (auto& [name, p] : files)
        total += fs::file_size(p, ec);

    const fs::path tmp = fs::path(out).concat(L".tmp");
    FILE* o = _wfopen(tmp.wstring().c_str(), L"wb");
    if (!o)
        return false;
    std::vector<uint8_t> buffer(4 << 20);
    uint64_t written = 0;
    int lastPercent = -5;
    std::vector<SetupFile> index;
    auto append = [&](const fs::path& src) -> bool
    {
        FILE* in = _wfopen(src.wstring().c_str(), L"rb");
        if (!in)
            return false;
        size_t n;
        while ((n = fread(buffer.data(), 1, buffer.size(), in)) > 0)
        {
            if (fwrite(buffer.data(), 1, n, o) != n) { fclose(in); return false; }
            written += n;
            const int percent = int(written * 100 / std::max<uint64_t>(1, total));
            if (percent >= lastPercent + 5)
            {
                lastPercent = percent - percent % 5;
                printf("[setup] %d%%\n", lastPercent);
                LOGFN("[setup] {}%", lastPercent);
            }
        }
        fclose(in);
        return true;
    };
    bool ok = append(self); // the setup program is this exe
    for (auto& [name, p] : files)
    {
        if (!ok) break;
        SetupFile f{ name, written, fs::file_size(p, ec) };
        ok = append(p);
        index.push_back(f);
    }
    if (ok)
    {
        std::vector<uint8_t> data(4);
        const uint32_t count = uint32_t(index.size());
        memcpy(data.data(), &count, 4);
        for (auto& f : index)
        {
            const uint16_t len = uint16_t(f.name.size());
            data.insert(data.end(), reinterpret_cast<const uint8_t*>(&len), reinterpret_cast<const uint8_t*>(&len) + 2);
            data.insert(data.end(), f.name.begin(), f.name.end());
            data.insert(data.end(), reinterpret_cast<const uint8_t*>(&f.offset), reinterpret_cast<const uint8_t*>(&f.offset) + 8);
            data.insert(data.end(), reinterpret_cast<const uint8_t*>(&f.size), reinterpret_cast<const uint8_t*>(&f.size) + 8);
        }
        uint8_t footer[24];
        const uint64_t indexOffset = written;
        const uint32_t indexSize = uint32_t(data.size()), version = 1;
        memcpy(footer, &indexOffset, 8);
        memcpy(footer + 8, &indexSize, 4);
        memcpy(footer + 12, &version, 4);
        memcpy(footer + 16, kSetupMagic, 8);
        ok = fwrite(data.data(), 1, data.size(), o) == data.size() && fwrite(footer, 1, 24, o) == 24;
    }
    ok = fclose(o) == 0 && ok;
    if (ok)
    {
        if (fs::exists(out, ec))
            fs::rename(out, fs::path(out).concat(L".previous"), ec); // the older setup is kept
        fs::rename(tmp, out, ec);
        ok = !ec;
    }
    LOGFN("[setup] {} {} ({} files, {:.0f} MB)", U8(out), ok ? "written" : "FAILED", index.size(), double(written) / (1024.0 * 1024.0));
    printf("Report: %s %s\n", U8(out).c_str(), ok ? "written" : "FAILED");
    return ok;
}

int Launcher::RunSetup(const std::filesystem::path& setupExe, const std::vector<SetupFile>& files, int argc, char* argv[])
{
    const TestOptions test = ParseTestOptions(argc, argv);
    g_setupFile = setupExe;
    g_setupFiles = files;
    for (const auto& f : files)
        if (f.name == "Torchlight.pak")
        {
            Config::GamePath = setupExe; // fonts and art are read from the pak inside the setup exe
            FileSystem::MountPakAt(setupExe, f.offset);
        }
    // an earlier install is updated in place (its UserData stays as it is)
    g_installDir = !test.dir.empty() ? std::filesystem::u8path(test.dir) : std::filesystem::path(L"C:\\Games\\Torchlight Recompiled");
    g_setupLocation = Config::GetDataLocation(); // an update keeps the earlier choice (default: game folder)
    LOGFN("[setup] {} ({} files), install folder {}", U8(setupExe), files.size(), U8(g_installDir));
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ShowSetupOptions();
    const int result = RunWindow("Torchlight Recompiled Setup", test);
    if (g_worker.joinable())
        g_worker.join();
    CoUninitialize();
    os::logger::Flush();
    return result;
}

int Launcher::RunUninstall(const std::filesystem::path& exeRoot, int argc, char* argv[])
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const TestOptions test = ParseTestOptions(argc, argv);
    fs::path dir;
    for (int i = 1; i + 1 < argc; i++)
        if (std::string_view(argv[i]) == "--uninstall-from")
            dir = fs::u8path(argv[i + 1]);
    if (dir.empty())
    {
        // started from the install folder: run from a temporary copy, so every file there can be removed
        const fs::path temp = fs::temp_directory_path(ec) / "Torchlight Recompiled Uninstall";
        fs::create_directories(temp, ec);
        fs::copy_file(os::process::GetExecutablePath(), temp / "TorchlightRecomp.exe", fs::copy_options::overwrite_existing, ec);
        fs::copy_file(exeRoot / "dxcompiler.dll", temp / "dxcompiler.dll", fs::copy_options::overwrite_existing, ec);
        fs::path root = exeRoot;
        while (!root.has_filename() && root.has_parent_path() && root != root.parent_path())
            root = root.parent_path(); // no trailing backslash (it would escape the closing quote)
        std::wstring args = L"--uninstall --uninstall-from \"" + root.wstring() + L"\"";
        for (int i = 1; i < argc; i++)
            if (std::string_view(argv[i]) != "--uninstall")
                args += L" \"" + fs::u8path(argv[i]).wstring() + L"\"";
        StartExe(temp / "TorchlightRecomp.exe", args);
        return 0;
    }
    g_uninstallDir = dir;
    g_exeRoot = dir;
    Config::GamePath = dir / "Torchlight.pak";
    FileSystem::MountPakAt(Config::GamePath, 0);
    const fs::path data = Config::DataFolder(dir, Config::GetDataLocation());
    if (fs::exists(data, ec))
        g_dataDir = data;
    LOGFN("[uninstall] folder {}, saves {}", U8(dir), U8(g_dataDir));
    ShowUninstallOptions();
    const int result = RunWindow("Torchlight Recompiled Uninstall", test);
    if (g_worker.joinable())
        g_worker.join();
    os::logger::Flush();

    // the temporary copy removes itself a moment after it closes
    const fs::path self = os::process::GetExecutablePath();
    if (self.parent_path().filename() == "Torchlight Recompiled Uninstall")
    {
        std::wstring cmd = L"cmd.exe /c ping 127.0.0.1 -n 3 > nul & rmdir /s /q \"" + self.parent_path().wstring() + L"\"";
        STARTUPINFOW si{ sizeof(si) };
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
    return result;
}
