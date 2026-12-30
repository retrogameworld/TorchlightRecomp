// Step 8 - in-game PC settings menu. See settings_menu.h.
//
// Drawn with Dear ImGui's draw lists only (no ImGui windows/widgets): our own Torchlight-like look
// (dark brown panel, gold frame and corner gems, red/orange highlight bar like the game's selected
// buttons) with the game's own menu font (Berlin Sans Demi Bold, media/UI/BRLNSDB.TTF, read from the
// player's pak.zip at runtime - nothing from the game is shipped). Navigation is our own code, so the
// controller, keyboard, mouse and test scripts all go through the same few functions.
#include <stdafx.h>
#include "settings_menu.h"
#include <imgui.h>
#include <gpu/video.h>
#include <hid/hid.h>
#include <user/config.h>
#include <user/pc_overrides.h>
#include <os/logger.h>
#include <cpu/ppc_context.h>
#include <kernel/function.h>
#include <hid/kbm_input.h>
#include "ui_style.h"
#include "text_entry.h"
#include "achievements.h"

namespace
{
    // Step 9b: Controls page (key bindings) inside the settings menu
    bool g_controlsPage = false;
    int g_ctrlSel = 0, g_ctrlCol = 0, g_ctrlScroll = 0;
    bool g_ctrlCapturing = false;
    // Step 9b: achievement icons packed into the font atlas
    struct IconRect { int color = -1, gray = -1; };
    std::vector<IconRect> g_iconRects;

    // --- shared state (any thread) ---------------------------------------------------------------
    std::atomic<bool> g_open{ false };
    std::atomic<bool> g_toggleRequest{ false };
    std::atomic<bool> g_openAtStart{ false };
    std::atomic<bool> g_blockUntilRelease{ false };
    std::atomic<bool> g_justOpened{ false };
    std::atomic<bool> g_padPrompt{ false }; // Step 40: controller prompt shown (game paused)
    std::mutex g_mutex; // g_onClose, g_mouse
    std::function<void()> g_onClose;
    bool g_fromGame = false;

    struct MouseInput
    {
        float x = -1, y = -1;      // window pixels (or 1280x720 units when script = true)
        bool script = false;
        int clicks = 0;
        int rightClicks = 0;
        float wheel = 0;
        bool moved = false;
    };
    MouseInput g_mouse;

    // --- render thread state -----------------------------------------------------------------------
    ImGuiContext* g_ctx = nullptr;
    float g_fontPx = 0;
    ImFont* g_font = nullptr;
    ImFont* g_fontTitle = nullptr;
    ImFont* g_fontSmall = nullptr;
    std::vector<uint8_t> g_bodyFontData, g_titleFontData;
    bool g_fontsLoaded = false;

    int g_selected = 0;
    uint16_t g_prevButtons = 0;
    int g_heldDir = 0;            // -2 up, +2 down, -1 left, +1 right
    double g_repeatAt = 0;
    double g_openTime = 0;
    std::string g_status;
    double g_statusTime = -100;
    float g_mouseX = -1, g_mouseY = -1; // canvas pixels
    bool g_mouseActive = false;

    double Now()
    {
        static const auto start = std::chrono::steady_clock::now();
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    }

    void SetStatus(std::string s)
    {
        g_status = std::move(s);
        g_statusTime = Now();
    }

    // --- options -----------------------------------------------------------------------------------
    struct Row
    {
        const char* label;
        const char* help;
        std::function<std::string()> value;
        std::function<void(int)> change; // -1 / +1
        std::function<bool()> enabled;
        bool isButton = false;
    };

    const float kScales[] = { 0.5f, 0.75f, 1.0f, 1.25f, 1.5f, 1.75f, 2.0f, 2.5f, 3.0f, 3.5f, 4.0f };
    const int kFps[] = { 30, 60, 120, 144, 165, 240, 0 };
    struct Preset { uint32_t w, h; const char* name; };
    const Preset kPresets[] = { { 1280, 720, "720p" }, { 1920, 1080, "1080p" }, { 2560, 1440, "1440p" }, { 3840, 2160, "4K" } };

    template<typename T> int Cycle(int index, int count, int dir) { return ((index + dir) % count + count) % count; }

    void SaveConfig()
    {
        Config::Save();
    }

    std::string Fmt(float v) { return fmt::format("{:.2f}x", v); }

    std::vector<Row> BuildRows()
    {
        std::vector<Row> rows;
        rows.push_back({ "Display Mode",
            "Windowed, borderless fullscreen (desktop resolution) or exclusive fullscreen (switches the monitor to the chosen resolution / refresh rate).",
            [] {
                switch (Config::Display)
                {
                case Config::DisplayMode::Windowed: return std::string("Windowed");
                case Config::DisplayMode::Borderless: return std::string("Borderless Fullscreen");
                default: return std::string("Fullscreen (Exclusive)");
                }
            },
            [](int dir) {
                Config::Display = Config::DisplayMode(Cycle<int>(int(Config::Display), 3, dir));
                Config::Saved.display = Config::Display;
                Video::RequestDisplayModeChange();
                SaveConfig();
                if (!Video::GetDisplayInfo().windowShown)
                    SetStatus("(hidden test window: only its size follows the mode)");
            },
            [] { return true; } });

        rows.push_back({ "Resolution",
            "Render resolution. Auto = the window / screen size. The game keeps its 1280x720 layout; every render target is scaled per axis (like Xenia), so 3D and UI are drawn at this size.",
            [] {
                const auto info = Video::GetDisplayInfo();
                switch (Config::Resolution)
                {
                case Config::ResolutionMode::Auto: return fmt::format("Auto ({}x{})", info.renderWidth, info.renderHeight);
                case Config::ResolutionMode::Native: return fmt::format("Native ({}x{})", info.desktopWidth, info.desktopHeight);
                case Config::ResolutionMode::Custom: return fmt::format("Custom ({}x{})", info.renderWidth, info.renderHeight);
                default:
                    for (auto& p : kPresets)
                        if (p.w == Config::RenderWidth && p.h == Config::RenderHeight)
                            return fmt::format("{}x{} ({})", p.w, p.h, p.name);
                    return fmt::format("{}x{}", Config::RenderWidth, Config::RenderHeight);
                }
            },
            [](int dir) {
                // order: Auto, Native, 720p, 1080p, 1440p, 4K, Custom
                int index = 0;
                switch (Config::Resolution)
                {
                case Config::ResolutionMode::Auto: index = 0; break;
                case Config::ResolutionMode::Native: index = 1; break;
                case Config::ResolutionMode::Custom: index = 6; break;
                default:
                    index = 2;
                    for (int i = 0; i < 4; i++)
                        if (Config::RenderWidth >= kPresets[i].w) index = 2 + i;
                    break;
                }
                index = Cycle<int>(index, 7, dir);
                auto info = Video::GetDisplayInfo();
                Video::GetTargetScale(info.scaleX, info.scaleY);
                if (index == 0) Config::Resolution = Config::ResolutionMode::Auto;
                else if (index == 1) Config::Resolution = Config::ResolutionMode::Native;
                else if (index == 6)
                {
                    Config::Resolution = Config::ResolutionMode::Custom;
                    Config::ResolutionScaleX = info.scaleX;
                    Config::ResolutionScaleY = info.scaleY;
                }
                else
                {
                    Config::Resolution = Config::ResolutionMode::Fixed;
                    Config::RenderWidth = kPresets[index - 2].w;
                    Config::RenderHeight = kPresets[index - 2].h;
                }
                Config::Saved.resolution = Config::Resolution;
                Config::Saved.renderWidth = Config::RenderWidth;
                Config::Saved.renderHeight = Config::RenderHeight;
                Config::Saved.scaleX = Config::ResolutionScaleX;
                Config::Saved.scaleY = Config::ResolutionScaleY;
                if (Config::Display == Config::DisplayMode::Fullscreen)
                    Video::RequestDisplayModeChange(); // the monitor mode follows the resolution
                SaveConfig();
            },
            [] { return true; } });

        auto scaleRow = [&](bool x)
        {
            rows.push_back({ x ? "Resolution Scale X" : "Resolution Scale Y",
                "Render scale per axis: 1x = 720p, 1.5x = 1080p, 2x = 1440p, 3x = 4K. Changing it sets Resolution to Custom.",
                [x] {
                    float sx, sy;
                    Video::GetTargetScale(sx, sy); // what the settings ask for (applied at the next frame)
                    const float s = x ? sx : sy;
                    const uint32_t px = uint32_t(std::ceil((x ? 1280.0f : 720.0f) * s - 0.01f));
                    return fmt::format("{} ({} px)", Fmt(s), px);
                },
                [x](int dir) {
                    auto info = Video::GetDisplayInfo();
                    Video::GetTargetScale(info.scaleX, info.scaleY);
                    const float cur = x ? info.scaleX : info.scaleY;
                    float next = cur;
                    if (dir > 0)
                    {
                        next = kScales[0];
                        bool found = false;
                        for (float v : kScales) if (v > cur + 0.01f) { next = v; found = true; break; }
                        if (!found) next = kScales[0];
                    }
                    else
                    {
                        next = kScales[std::size(kScales) - 1];
                        bool found = false;
                        for (int i = int(std::size(kScales)) - 1; i >= 0; i--) if (kScales[i] < cur - 0.01f) { next = kScales[i]; found = true; break; }
                        if (!found) next = kScales[std::size(kScales) - 1];
                    }
                    if (Config::Resolution != Config::ResolutionMode::Custom)
                    {
                        Config::ResolutionScaleX = info.scaleX;
                        Config::ResolutionScaleY = info.scaleY;
                    }
                    Config::Resolution = Config::ResolutionMode::Custom;
                    (x ? Config::ResolutionScaleX : Config::ResolutionScaleY) = next;
                    Config::Saved.resolution = Config::Resolution;
                    Config::Saved.scaleX = Config::ResolutionScaleX;
                    Config::Saved.scaleY = Config::ResolutionScaleY;
                    if (Config::Display == Config::DisplayMode::Fullscreen)
                        Video::RequestDisplayModeChange();
                    SaveConfig();
                },
                [] { return true; } });
        };
        scaleRow(true);
        scaleRow(false);

        rows.push_back({ "Refresh Rate",
            "Monitor refresh rate in exclusive fullscreen (Display Mode = Fullscreen). Desktop = keep the current rate.",
            [] {
                if (Config::FullscreenRefresh == 0)
                    return fmt::format("Desktop ({} Hz)", Video::GetDisplayInfo().desktopRefresh);
                return fmt::format("{} Hz", Config::FullscreenRefresh);
            },
            [](int dir) {
                auto rates = Video::GetDisplayInfo().refreshRates;
                rates.insert(rates.begin(), 0u);
                int index = 0;
                for (size_t i = 0; i < rates.size(); i++) if (rates[i] == Config::FullscreenRefresh) index = int(i);
                index = Cycle<int>(index, int(rates.size()), dir);
                Config::FullscreenRefresh = rates[index];
                Config::Saved.fullscreenRefresh = Config::FullscreenRefresh;
                Video::RequestDisplayModeChange();
                SaveConfig();
            },
            [] { return Config::Display == Config::DisplayMode::Fullscreen; } });

        rows.push_back({ "V-Sync",
            "Wait for the monitor refresh when showing a frame (no tearing). Off = lowest latency.",
            [] { return std::string(Config::VSync ? "On" : "Off"); },
            [](int) {
                Config::VSync = !Config::VSync;
                Config::Saved.vsync = Config::VSync;
                SaveConfig();
            },
            [] { return true; } });

        rows.push_back({ "FPS Limit",
            "Frame rate cap. The game runs at the same speed at any frame rate (60 = the console's rate).",
            [] { return Config::FpsLimit <= 0 ? std::string("Unlimited") : fmt::format("{} fps", Config::FpsLimit); },
            [](int dir) {
                int index = 2;
                for (int i = 0; i < int(std::size(kFps)); i++) if (kFps[i] == std::max(0, Config::FpsLimit)) index = i;
                index = Cycle<int>(index, int(std::size(kFps)), dir);
                Config::FpsLimit = kFps[index];
                Config::Saved.fpsLimit = Config::FpsLimit;
                SaveConfig();
            },
            [] { return true; } });

        rows.push_back({ "Anti-Aliasing",
            "FXAA smooths jagged edges of the 3D scene (menus and text stay sharp). Extreme = strongest (FXAA 3.11 quality 39).",
            [] {
                switch (Config::AntiAliasingMode)
                {
                case Config::AntiAliasing::Off: return std::string("Off");
                case Config::AntiAliasing::Fxaa: return std::string("FXAA");
                default: return std::string("FXAA Extreme");
                }
            },
            [](int dir) {
                Config::AntiAliasingMode = Config::AntiAliasing(Cycle<int>(int(Config::AntiAliasingMode), 3, dir));
                Config::Saved.antiAliasing = Config::AntiAliasingMode;
                SaveConfig();
            },
            [] { return true; } });

        rows.push_back({ "Vibration",
            "Controller rumble. Never used while the game window is in the background.",
            [] { return std::string(Config::Vibration ? "On" : "Off"); },
            [](int) {
                Config::Vibration = !Config::Vibration;
                Config::Saved.vibration = Config::Vibration;
                if (!Config::Vibration) { XAMINPUT_VIBRATION off{ 0, 0 }; hid::SetState(0, &off); }
                SaveConfig();
            },
            [] { return true; } });

        // Issue #1: Button Icons (Auto / PlayStation / Xbox). Auto = follow the controller (Step 34). Icons change at
        // once; button names inside the game's own texts follow at the next start.
        rows.push_back({ "Button Icons",
            "Button pictures. Auto follows the controller in use. Pick PlayStation or Xbox if the wrong ones show (some texts update after a restart).",
            [] {
                switch (Config::ButtonIcons)
                {
                case Config::ButtonIconMode::PlayStation: return std::string("PlayStation");
                case Config::ButtonIconMode::Xbox: return std::string("Xbox");
                default: return fmt::format("Auto ({})", hid::DetectedXboxPad() ? "Xbox" : "PlayStation");
                }
            },
            [](int dir) {
                Config::ButtonIcons = Config::ButtonIconMode(Cycle<int>(int(Config::ButtonIcons), 3, dir));
                Config::Saved.buttonIcons = Config::ButtonIcons;
                if (Config::ApplyButtonIcons(hid::DetectedXboxPad() ? Config::ButtonStyle::Xbox : Config::ButtonStyle::PlayStation)
                    && Video::IsCreated())
                    Video::ReloadButtonGlyphs();
                SaveConfig();
            },
            [] { return true; } });
        // (Step 14: no "PC Text" row: always PC wording.)

        if (Config::KeyboardMouse) // Step 13: controller only - no keyboard / mouse bindings page
        rows.push_back({ "Controls", "Keyboard and mouse controls: two keys per action, mouse buttons and wheel included. Saved to controls.txt in the user folder.",
            [] { return std::string(); }, [](int) { g_controlsPage = true; g_ctrlSel = 0; g_ctrlCol = 0; g_ctrlScroll = 0; g_ctrlCapturing = false; LOGFN("[ui] controls page opened"); },
            [] { return true; }, true });

        rows.push_back({ "Back", "Close this menu (Circle). Settings are saved automatically.",
            [] { return std::string(); }, [](int) { SettingsMenu::Close(); }, [] { return true; }, true });
        return rows;
    }

    std::vector<Row>& Rows()
    {
        static std::vector<Row> rows = BuildRows();
        return rows;
    }

    // --- fonts -------------------------------------------------------------------------------------
    void LoadFontFiles()
    {
        if (g_fontsLoaded)
            return;
        g_fontsLoaded = true;
        const auto pak = Config::GamePath / "pak.zip";
        if (!PcOverrides::ReadZipEntry(pak, "media/UI/BRLNSDB.TTF", g_bodyFontData))
            LOGFN_WARNING("[ui] menu font media/UI/BRLNSDB.TTF not found in pak.zip, using the built-in font");
        if (!PcOverrides::ReadZipEntry(pak, "media/UI/Torchlight Regular.ttf", g_titleFontData))
            g_titleFontData.clear();
    }

    void BuildFonts(float u)
    {
        const float px = std::max(10.0f, std::round(25.0f * u));
        if (std::abs(px - g_fontPx) < 1.0f && g_font)
            return;
        g_fontPx = px;
        LoadFontFiles();
        ImGuiIO& io = ImGui::GetIO();
        io.Fonts->Clear();
        ImFontConfig cfg;
        cfg.FontDataOwnedByAtlas = false;
        cfg.OversampleH = 2;
        cfg.OversampleV = 1;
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
        g_font = add(g_bodyFontData, px);
        g_fontSmall = add(g_bodyFontData, std::round(19.0f * u));
        g_fontTitle = add(g_titleFontData.empty() ? g_bodyFontData : g_titleFontData, std::round(46.0f * u));

        // Step 9b: achievement icons (from the game's XDBF title data) as custom atlas rectangles,
        // a colour and a desaturated copy each.
        g_iconRects.clear();
        const int iconCount = std::min(Achievements::IconCount(), 64);
        const int iconSize = int(std::clamp(std::round(64.0f * u), 32.0f, 128.0f));
        for (int i = 0; i < iconCount; i++)
            g_iconRects.push_back({ io.Fonts->AddCustomRectRegular(iconSize, iconSize), io.Fonts->AddCustomRectRegular(iconSize, iconSize) });
        io.Fonts->Build();
        if (!g_iconRects.empty())
        {
            unsigned char* atlas = nullptr;
            int tw = 0, th = 0;
            io.Fonts->GetTexDataAsRGBA32(&atlas, &tw, &th);
            for (int i = 0; i < int(g_iconRects.size()); i++)
            {
                int w = 0, h = 0;
                std::vector<uint8_t> rgba;
                if (!atlas || !Achievements::IconPixels(i, w, h, rgba) || w <= 0 || h <= 0)
                {
                    g_iconRects[i] = {};
                    continue;
                }
                for (int pass = 0; pass < 2; pass++)
                {
                    const ImFontAtlasCustomRect* r = io.Fonts->GetCustomRectByIndex(pass ? g_iconRects[i].gray : g_iconRects[i].color);
                    for (int y = 0; y < r->Height; y++)
                        for (int x = 0; x < r->Width; x++)
                        {
                            // box filter from the source size to the atlas size
                            const int sx0 = x * w / r->Width, sx1 = std::max(sx0 + 1, (x + 1) * w / r->Width);
                            const int sy0 = y * h / r->Height, sy1 = std::max(sy0 + 1, (y + 1) * h / r->Height);
                            float acc[4] = {};
                            int cnt = 0;
                            for (int yy = sy0; yy < sy1; yy++)
                                for (int xx = sx0; xx < sx1; xx++, cnt++)
                                    for (int c = 0; c < 4; c++) acc[c] += rgba[(size_t(yy) * w + xx) * 4 + c];
                            for (float& a : acc) a /= float(cnt);
                            if (pass)
                            {
                                const float l = acc[0] * 0.3f + acc[1] * 0.59f + acc[2] * 0.11f;
                                acc[0] = acc[1] = acc[2] = l * 0.8f;
                            }
                            unsigned char* d = atlas + (size_t(r->Y + y) * tw + r->X + x) * 4;
                            for (int c = 0; c < 4; c++) d[c] = uint8_t(std::clamp(acc[c], 0.0f, 255.0f));
                        }
                }
            }
            LOGFN("[ui] {} achievement icons packed into the overlay atlas", g_iconRects.size());
        }
        io.Fonts->SetTexID(ImTextureID(0)); // video.cpp uploads the new atlas
    }

    // --- drawing helpers ---------------------------------------------------------------------------
    const ImU32 kGold = IM_COL32(214, 168, 86, 255);
    const ImU32 kGoldDark = IM_COL32(120, 88, 44, 255);
    const ImU32 kTitle = IM_COL32(246, 196, 92, 255);
    const ImU32 kText = IM_COL32(240, 228, 200, 255);
    const ImU32 kTextDim = IM_COL32(128, 116, 96, 255);
    const ImU32 kValue = IM_COL32(255, 222, 140, 255);
    const ImU32 kHelp = IM_COL32(214, 200, 166, 255);
    const ImU32 kStatus = IM_COL32(255, 160, 80, 255);

    void TextShadow(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 col, const char* text, float u)
    {
        const float o = std::max(1.0f, 2.0f * u);
        dl->AddText(font, size, ImVec2(pos.x + o, pos.y + o), IM_COL32(0, 0, 0, 200), text);
        dl->AddText(font, size, pos, col, text);
    }

    void Gem(ImDrawList* dl, ImVec2 c, float r, ImU32 col)
    {
        dl->AddQuadFilled(ImVec2(c.x, c.y - r), ImVec2(c.x + r, c.y), ImVec2(c.x, c.y + r), ImVec2(c.x - r, c.y), col);
        dl->AddQuad(ImVec2(c.x, c.y - r), ImVec2(c.x + r, c.y), ImVec2(c.x, c.y + r), ImVec2(c.x - r, c.y), IM_COL32(60, 40, 20, 255), 1.0f);
    }

    void Arrow(ImDrawList* dl, ImVec2 c, float s, int dir, ImU32 col)
    {
        if (dir < 0)
            dl->AddTriangleFilled(ImVec2(c.x - s, c.y), ImVec2(c.x + s * 0.7f, c.y - s), ImVec2(c.x + s * 0.7f, c.y + s), col);
        else
            dl->AddTriangleFilled(ImVec2(c.x + s, c.y), ImVec2(c.x - s * 0.7f, c.y + s), ImVec2(c.x - s * 0.7f, c.y - s), col);
    }

    // Controller glyphs for the hint bar (PlayStation: cross / circle, Xbox: A / B).
    float PadGlyph(ImDrawList* dl, ImVec2 c, float r, bool confirm, float u)
    {
        const bool ps = Config::Buttons == Config::ButtonStyle::PlayStation;
        if (ps)
        {
            dl->AddCircleFilled(c, r, IM_COL32(30, 30, 34, 255), 24);
            dl->AddCircle(c, r, IM_COL32(150, 150, 160, 255), 24, 1.2f * u);
            const float s = r * 0.5f, t = std::max(1.5f, 2.2f * u);
            if (confirm)
            {
                const ImU32 col = IM_COL32(140, 180, 255, 255);
                dl->AddLine(ImVec2(c.x - s, c.y - s), ImVec2(c.x + s, c.y + s), col, t);
                dl->AddLine(ImVec2(c.x - s, c.y + s), ImVec2(c.x + s, c.y - s), col, t);
            }
            else
            {
                dl->AddCircle(c, s * 1.05f, IM_COL32(255, 110, 110, 255), 20, t);
            }
        }
        else
        {
            dl->AddCircleFilled(c, r, confirm ? IM_COL32(60, 160, 60, 255) : IM_COL32(200, 50, 40, 255), 24);
            const char* letter = confirm ? "A" : "B";
            const float size = r * 1.4f;
            ImVec2 ts = g_font->CalcTextSizeA(size, FLT_MAX, 0, letter);
            dl->AddText(g_font, size, ImVec2(c.x - ts.x * 0.5f, c.y - ts.y * 0.5f), IM_COL32(255, 255, 255, 255), letter);
        }
        return r * 2;
    }

    void KeyCap(ImDrawList* dl, ImVec2 pos, float h, const char* text, float size, float u, float& width)
    {
        ImVec2 ts = g_fontSmall->CalcTextSizeA(size, FLT_MAX, 0, text);
        width = ts.x + 12 * u;
        dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + h), IM_COL32(40, 32, 24, 255), 3 * u);
        dl->AddRect(pos, ImVec2(pos.x + width, pos.y + h), kGoldDark, 3 * u, 0, 1.2f * u);
        dl->AddText(g_fontSmall, size, ImVec2(pos.x + 6 * u, pos.y + (h - ts.y) * 0.5f), kText, text);
    }

    // --- input -------------------------------------------------------------------------------------
    bool Enabled(int i) { return Rows()[i].enabled(); }

    void Move(int dir)
    {
        const int n = int(Rows().size());
        for (int k = 0; k < n; k++)
        {
            g_selected = (g_selected + dir + n) % n;
            if (Enabled(g_selected))
                break;
        }
    }

    void Change(int dir, bool activate = false)
    {
        auto& row = Rows()[g_selected];
        if (!row.enabled() || (row.isButton && !activate))
            return;
        row.change(dir);
        if (!row.isButton)
            LOGFN("[ui] settings: {} -> {}", row.label, row.value());
    }

    void HandlePad(const XAMINPUT_GAMEPAD& pad, double now)
    {
        uint16_t b = pad.wButtons;
        // left stick as D-pad
        if (pad.sThumbLY > 16000) b |= XAMINPUT_GAMEPAD_DPAD_UP;
        if (pad.sThumbLY < -16000) b |= XAMINPUT_GAMEPAD_DPAD_DOWN;
        if (pad.sThumbLX > 16000) b |= XAMINPUT_GAMEPAD_DPAD_RIGHT;
        if (pad.sThumbLX < -16000) b |= XAMINPUT_GAMEPAD_DPAD_LEFT;

        const uint16_t pressed = b & ~g_prevButtons;
        g_prevButtons = b;

        if (pressed & (XAMINPUT_GAMEPAD_B | XAMINPUT_GAMEPAD_START))
        {
            SettingsMenu::Close();
            return;
        }
        if (pressed & XAMINPUT_GAMEPAD_A)
        {
            g_mouseActive = false;
            Change(+1, true);
            return;
        }

        int dir = 0;
        if (b & XAMINPUT_GAMEPAD_DPAD_UP) dir = -2;
        else if (b & XAMINPUT_GAMEPAD_DPAD_DOWN) dir = 2;
        else if (b & XAMINPUT_GAMEPAD_DPAD_LEFT) dir = -1;
        else if (b & XAMINPUT_GAMEPAD_DPAD_RIGHT) dir = 1;

        bool fire = false;
        if (dir != g_heldDir)
        {
            g_heldDir = dir;
            if (dir != 0)
            {
                fire = true;
                g_repeatAt = now + 0.40;
            }
        }
        else if (dir != 0 && now >= g_repeatAt)
        {
            fire = true;
            g_repeatAt = now + (std::abs(dir) == 2 ? 0.11 : 0.18);
        }
        if (!fire)
            return;
        g_mouseActive = false;
        if (dir == -2) Move(-1);
        else if (dir == 2) Move(1);
        else Change(dir);
    }
}

// =================================================================================================

void SettingsMenu::Open(bool fromGame, std::function<void()> onClose)
{
    {
        std::lock_guard lock(g_mutex);
        if (g_open)
        {
            if (onClose) onClose();
            return;
        }
        g_onClose = std::move(onClose);
        g_fromGame = fromGame;
    }
    g_justOpened = true;
    g_open = true;
    LOGFN("[ui] PC settings menu opened ({})", fromGame ? "Options -> PC Settings" : "F1 / PS button");
}

void SettingsMenu::Close()
{
    std::function<void()> onClose;
    {
        std::lock_guard lock(g_mutex);
        if (!g_open)
            return;
        onClose = std::move(g_onClose);
        g_onClose = nullptr;
    }
    g_blockUntilRelease = true;
    g_controlsPage = false;
    g_ctrlCapturing = false;
    g_open = false;
    LOGFN("[ui] PC settings menu closed");
    if (onClose)
        onClose();
}

void SettingsMenu::Toggle()
{
    g_toggleRequest = true;
}

void SettingsMenu::OpenAtStart()
{
    g_openAtStart = true;
}

bool SettingsMenu::IsOpen()
{
    return g_open;
}

void SettingsMenu::BlockUntilRelease()
{
    g_blockUntilRelease = true;
}

void SettingsMenu::FilterGamePad(XAMINPUT_GAMEPAD& pad)
{
    if (g_padPrompt) // Step 40
    {
        pad = {};
        return;
    }
    // Step 9b: the name entry and the achievement list are modal too (like the console's system UI)
    if (g_open || TextEntry::IsOpen() || Achievements::IsListOpen())
    {
        memset(&pad, 0, sizeof(pad));
        return;
    }
    if (g_blockUntilRelease)
    {
        const bool neutral = (pad.wButtons & ~hid::PAD_GUIDE) == 0 && std::abs(int(pad.sThumbLX)) < 8000 && std::abs(int(pad.sThumbLY)) < 8000 &&
            pad.bLeftTrigger < 30 && pad.bRightTrigger < 30;
        if (neutral)
            g_blockUntilRelease = false;
        else
            memset(&pad, 0, sizeof(pad));
    }
}

void SettingsMenu::OnSDLEvent(const SDL_Event& event)
{
    if (!g_open)
        return; // clicks / wheel while the menu is closed belong to nobody
    std::lock_guard lock(g_mutex);
    switch (event.type)
    {
    case SDL_MOUSEMOTION:
        g_mouse.x = float(event.motion.x);
        g_mouse.y = float(event.motion.y);
        g_mouse.script = false;
        g_mouse.moved = true;
        break;
    case SDL_MOUSEBUTTONDOWN:
        g_mouse.x = float(event.button.x);
        g_mouse.y = float(event.button.y);
        g_mouse.script = false;
        if (event.button.button == SDL_BUTTON_LEFT) g_mouse.clicks++;
        else if (event.button.button == SDL_BUTTON_RIGHT) g_mouse.rightClicks++;
        break;
    case SDL_MOUSEWHEEL:
        g_mouse.wheel += float(event.wheel.y);
        break;
    }
}

void SettingsMenu::ScriptMouse(float x, float y, bool click, float wheel)
{
    if (!g_open)
        return;
    std::lock_guard lock(g_mutex);
    g_mouse.x = x;
    g_mouse.y = y;
    g_mouse.script = true;
    g_mouse.moved = true;
    if (click) g_mouse.clicks++;
    g_mouse.wheel += wheel;
}

static void DrawControlsPage(ImDrawList* dl, float W, float H, float u, double now, const XAMINPUT_GAMEPAD& pad, int canvasX, int canvasY);

// The PC settings panel (Step 8), drawn into the overlay frame.
static void DrawSettingsPanel(ImDrawList* dl, float W, float H, float u, double now, const XAMINPUT_GAMEPAD& pad, int canvasX, int canvasY)
{
    if (g_controlsPage)
    {
        DrawControlsPage(dl, W, H, u, now, pad, canvasX, canvasY);
        if (g_controlsPage || !g_open)
            return;
        g_prevButtons = 0xFFFF; // the button that closed the controls page does nothing here
    }

    if (g_justOpened.exchange(false))
    {
        g_prevButtons = pad.wButtons | (pad.sThumbLY > 16000 ? XAMINPUT_GAMEPAD_DPAD_UP : 0) | (pad.sThumbLY < -16000 ? XAMINPUT_GAMEPAD_DPAD_DOWN : 0);
        g_heldDir = 0;
        g_openTime = now; // (the last selected row is kept between openings)
        g_status.clear();
    }
    else
    {
        HandlePad(pad, now);
        if (!g_open || g_controlsPage)
            return;
    }

    // Mouse (window pixels -> canvas pixels; scripts use 1280x720 units)
    int clicks = 0, rightClicks = 0;
    float wheel = 0;
    {
        std::lock_guard lock(g_mutex);
        if (g_mouse.moved || g_mouse.clicks || g_mouse.wheel != 0)
        {
            if (g_mouse.script) { g_mouseX = g_mouse.x * W / 1280.0f; g_mouseY = g_mouse.y * H / 720.0f; }
            else { g_mouseX = g_mouse.x - float(canvasX); g_mouseY = g_mouse.y - float(canvasY); }
            g_mouseActive = true;
        }
        clicks = g_mouse.clicks;
        rightClicks = g_mouse.rightClicks;
        wheel = g_mouse.wheel;
        g_mouse.clicks = g_mouse.rightClicks = 0;
        g_mouse.wheel = 0;
        g_mouse.moved = false;
    }
    if (rightClicks)
    {
        SettingsMenu::Close();
        return;
    }

    const float anim = float(std::clamp((now - g_openTime) / 0.15, 0.0, 1.0));
    const auto info = Video::GetDisplayInfo();
    auto& rows = Rows();

    // Background dim
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(0, 0, 0, int(150 * anim)));

    // Panel
    const float rowH = 40 * u;
    const float panelW = 860 * u;
    const float headerH = 104 * u, footerH = 130 * u;
    const float panelH = headerH + rowH * rows.size() + footerH;
    const float px = (W - panelW) * 0.5f, py = std::max(4 * u, (H - panelH) * 0.5f);
    const ImVec2 p0(px, py), p1(px + panelW, py + panelH);
    dl->AddRectFilled(ImVec2(p0.x + 8 * u, p0.y + 10 * u), ImVec2(p1.x + 8 * u, p1.y + 10 * u), IM_COL32(0, 0, 0, 120), 6 * u);
    dl->AddRectFilledMultiColor(p0, p1, IM_COL32(44, 32, 22, 248), IM_COL32(44, 32, 22, 248), IM_COL32(20, 14, 10, 250), IM_COL32(20, 14, 10, 250));
    dl->AddRect(p0, p1, kGoldDark, 0, 0, 4 * u);
    dl->AddRect(ImVec2(p0.x + 7 * u, p0.y + 7 * u), ImVec2(p1.x - 7 * u, p1.y - 7 * u), kGold, 0, 0, 1.5f * u);
    for (ImVec2 c : { p0, ImVec2(p1.x, p0.y), ImVec2(p0.x, p1.y), p1 })
        Gem(dl, c, 11 * u, kGold);

    // Title + info line
    {
        const char* title = "PC Settings";
        const float ts = g_fontTitle->FontSize;
        ImVec2 sz = g_fontTitle->CalcTextSizeA(ts, FLT_MAX, 0, title);
        TextShadow(dl, g_fontTitle, ts, ImVec2(px + (panelW - sz.x) * 0.5f, py + 14 * u), kTitle, title, u);
        std::string line = fmt::format("Render {}x{}  ({:.2f}x / {:.2f}x)    Output {}x{}    {:.0f} fps", info.renderWidth, info.renderHeight,
            info.scaleX, info.scaleY, info.outputWidth ? info.outputWidth : info.renderWidth, info.outputHeight ? info.outputHeight : info.renderHeight, info.fps);
        const float fs = g_fontSmall->FontSize;
        ImVec2 ls = g_fontSmall->CalcTextSizeA(fs, FLT_MAX, 0, line.c_str());
        dl->AddText(g_fontSmall, fs, ImVec2(px + (panelW - ls.x) * 0.5f, py + 66 * u), kHelp, line.c_str());
        const float ly = py + headerH - 10 * u;
        dl->AddLine(ImVec2(px + 40 * u, ly), ImVec2(px + panelW - 40 * u, ly), kGoldDark, 1.5f * u);
        Gem(dl, ImVec2(px + panelW * 0.5f, ly), 6 * u, kGold);
    }

    // Rows
    const float valueBoxW = 380 * u;
    const float rx0 = px + 30 * u, rx1 = px + panelW - 30 * u;
    int hovered = -1;
    for (int i = 0; i < int(rows.size()); i++)
    {
        auto& row = rows[i];
        const float y0 = py + headerH + i * rowH, y1 = y0 + rowH - 4 * u;
        const bool enabled = row.enabled();
        const bool inside = g_mouseActive && g_mouseX >= rx0 && g_mouseX <= rx1 && g_mouseY >= y0 && g_mouseY <= y1;
        if (inside && enabled)
        {
            hovered = i;
            g_selected = i;
        }
        const bool sel = (i == g_selected);
        if (sel)
        {
            dl->AddRectFilledMultiColor(ImVec2(rx0, y0), ImVec2(rx1, y1), IM_COL32(150, 40, 16, 235), IM_COL32(200, 76, 20, 235),
                IM_COL32(120, 26, 10, 235), IM_COL32(90, 20, 8, 235));
            dl->AddRect(ImVec2(rx0, y0), ImVec2(rx1, y1), kGold, 2 * u, 0, 1.5f * u);
        }
        const float fs = g_font->FontSize;
        const float ty = y0 + (rowH - 4 * u - fs) * 0.5f;
        if (row.isButton)
        {
            ImVec2 sz = g_font->CalcTextSizeA(fs, FLT_MAX, 0, row.label);
            TextShadow(dl, g_font, fs, ImVec2(px + (panelW - sz.x) * 0.5f, ty), sel ? kValue : kText, row.label, u);
            if (inside && clicks) { clicks = 0; row.change(1); if (!g_open) break; }
            continue;
        }
        TextShadow(dl, g_font, fs, ImVec2(rx0 + 16 * u, ty), enabled ? kText : kTextDim, row.label, u);

        const std::string value = row.value();
        const float vx1 = rx1 - 14 * u, vx0 = vx1 - valueBoxW;
        const float cy = (y0 + y1) * 0.5f;
        const ImU32 arrowCol = !enabled ? kTextDim : sel ? kValue : kGoldDark;
        Arrow(dl, ImVec2(vx0 + 12 * u, cy), 8 * u, -1, arrowCol);
        Arrow(dl, ImVec2(vx1 - 12 * u, cy), 8 * u, 1, arrowCol);
        ImVec2 vs = g_font->CalcTextSizeA(fs, FLT_MAX, 0, value.c_str());
        TextShadow(dl, g_font, fs, ImVec2((vx0 + vx1 - vs.x) * 0.5f, ty), !enabled ? kTextDim : sel ? kValue : kText, value.c_str(), u);

        if (inside && enabled && clicks)
        {
            clicks = 0;
            const int dir = g_mouseX < vx0 + 40 * u && g_mouseX >= vx0 ? -1 : 1;
            Change(dir);
        }
        if (inside && enabled && wheel != 0)
        {
            Change(wheel > 0 ? 1 : -1);
            wheel = 0;
        }
    }

    if (g_open)
    {
        // Footer: help for the selected row, status, button hints
        const float fy = py + headerH + rows.size() * rowH + 6 * u;
        dl->AddLine(ImVec2(px + 40 * u, fy), ImVec2(px + panelW - 40 * u, fy), kGoldDark, 1.5f * u);
        const float fs = g_fontSmall->FontSize;
        const auto& row = rows[std::clamp(g_selected, 0, int(rows.size()) - 1)];
        dl->AddText(g_fontSmall, fs, ImVec2(px + 44 * u, fy + 10 * u), kHelp, row.help, nullptr, panelW - 88 * u);
        if (!g_status.empty() && now - g_statusTime < 6.0)
            dl->AddText(g_fontSmall, fs, ImVec2(px + 44 * u, fy + 80 * u), kStatus, g_status.c_str());

        // hints (right to left)
        const float hy = py + panelH - 30 * u;
        float x = px + panelW - 40 * u;
        auto hint = [&](const char* label, int glyph)
        {
            ImVec2 ls = g_fontSmall->CalcTextSizeA(fs, FLT_MAX, 0, label);
            x -= ls.x;
            dl->AddText(g_fontSmall, fs, ImVec2(x, hy - ls.y * 0.5f), kText, label);
            x -= 8 * u;
            const float r = 11 * u;
            if (glyph == 0 || glyph == 1)
            {
                PadGlyph(dl, ImVec2(x - r, hy), r, glyph == 0, u);
                x -= 2 * r;
            }
            else
            {
                Arrow(dl, ImVec2(x - 8 * u, hy), 7 * u, 1, kValue);
                Arrow(dl, ImVec2(x - 26 * u, hy), 7 * u, -1, kValue);
                x -= 34 * u;
            }
            x -= 26 * u;
        };
        UiStyle::Hint(dl, x, hy, 1, "Esc", "Back", u);   // Step 9b: key caps after keyboard / mouse use
        UiStyle::Hint(dl, x, hy, 0, "Enter", "Change", u);
        hint("Change", 2);
        const char* keys = "Keyboard: arrows, Enter, Esc    Mouse    F1";
        if (Config::KeyboardMouse) // Step 13/14: controller only - no keyboard / mouse hint
            dl->AddText(g_fontSmall, fs * 0.85f, ImVec2(px + 44 * u, hy - fs * 0.45f), kTextDim, keys);
        (void)hovered;
    }
}

// Step 9b: Controls page - every keyboard / mouse action with two binding slots.
static void DrawControlsPage(ImDrawList* dl, float W, float H, float u, double now, const XAMINPUT_GAMEPAD& pad, int canvasX, int canvasY)
{
    using KbmInput::Action;
    const int actionCount = int(Action::Count);
    const int rowCount = actionCount + 2; // + Reset to Defaults + Back
    static uint16_t prev = 0;
    static int heldDir = 0;
    static double repeatAt = 0;
    static bool first = true;

    // input
    uint16_t b = pad.wButtons;
    if (pad.sThumbLY > 16000) b |= XAMINPUT_GAMEPAD_DPAD_UP;
    if (pad.sThumbLY < -16000) b |= XAMINPUT_GAMEPAD_DPAD_DOWN;
    if (pad.sThumbLX > 16000) b |= XAMINPUT_GAMEPAD_DPAD_RIGHT;
    if (pad.sThumbLX < -16000) b |= XAMINPUT_GAMEPAD_DPAD_LEFT;
    if (first) { prev = b | XAMINPUT_GAMEPAD_A; first = false; }
    const uint16_t pressed = b & ~prev;
    prev = b;

    auto activate = [&](int row)
    {
        if (row == actionCount)
        {
            KbmInput::ResetBindings();
            KbmInput::SaveBindings();
            SetStatus("All controls reset to the PC defaults.");
            LOGFN("[ui] controls reset to defaults");
        }
        else if (row == actionCount + 1)
        {
            g_controlsPage = false;
            first = true;
        }
        else
        {
            g_ctrlCapturing = true;
            KbmInput::BeginCapture();
        }
    };

    int clicks = 0, rightClicks = 0;
    float wheel = 0;
    {
        std::lock_guard lock(g_mutex);
        if (g_mouse.moved || g_mouse.clicks || g_mouse.wheel != 0)
        {
            if (g_mouse.script) { g_mouseX = g_mouse.x * W / 1280.0f; g_mouseY = g_mouse.y * H / 720.0f; }
            else { g_mouseX = g_mouse.x - float(canvasX); g_mouseY = g_mouse.y - float(canvasY); }
            g_mouseActive = true;
        }
        clicks = g_mouse.clicks;
        rightClicks = g_mouse.rightClicks;
        wheel = g_mouse.wheel;
        g_mouse.clicks = g_mouse.rightClicks = 0;
        g_mouse.wheel = 0;
        g_mouse.moved = false;
    }

    if (g_ctrlCapturing)
    {
        int code = 0;
        if (KbmInput::TakeCapturedCode(code))
        {
            g_ctrlCapturing = false;
            const Action a = Action(g_ctrlSel);
            if (code == SDL_SCANCODE_BACKSPACE || code == SDL_SCANCODE_DELETE) code = 0;
            if (code >= 0)
            {
                KbmInput::SetBinding(a, g_ctrlCol, code);
                KbmInput::SaveBindings();
                LOGFN("[ui] controls: {} slot {} -> {}", KbmInput::ActionName(a), g_ctrlCol + 1, KbmInput::CodeName(code));
                SetStatus(fmt::format("{} = {}", KbmInput::ActionName(a), KbmInput::CodeName(code)));
            }
            prev = 0xFFFF;
        }
        else if (pressed & XAMINPUT_GAMEPAD_B)
        {
            g_ctrlCapturing = false; // controller: cancel
        }
    }
    else
    {
        if (pressed & (XAMINPUT_GAMEPAD_B | XAMINPUT_GAMEPAD_START) || rightClicks)
        {
            g_controlsPage = false;
            first = true;
            return;
        }
        if (pressed & XAMINPUT_GAMEPAD_X && g_ctrlSel < actionCount)
        {
            KbmInput::SetBinding(Action(g_ctrlSel), g_ctrlCol, 0);
            KbmInput::SaveBindings();
        }
        if (pressed & XAMINPUT_GAMEPAD_A)
            activate(g_ctrlSel);
        int dir = 0;
        if (b & XAMINPUT_GAMEPAD_DPAD_UP) dir = -2;
        else if (b & XAMINPUT_GAMEPAD_DPAD_DOWN) dir = 2;
        else if (b & XAMINPUT_GAMEPAD_DPAD_LEFT) dir = -1;
        else if (b & XAMINPUT_GAMEPAD_DPAD_RIGHT) dir = 1;
        bool fire = false;
        if (dir != heldDir) { heldDir = dir; if (dir) { fire = true; repeatAt = now + 0.4; } }
        else if (dir && now >= repeatAt) { fire = true; repeatAt = now + 0.1; }
        if (fire)
        {
            g_mouseActive = false;
            if (dir == -2) g_ctrlSel = (g_ctrlSel + rowCount - 1) % rowCount;
            else if (dir == 2) g_ctrlSel = (g_ctrlSel + 1) % rowCount;
            else g_ctrlCol = dir < 0 ? 0 : 1;
        }
        if (wheel != 0)
            g_ctrlScroll -= int(wheel) * 2;
    }
    if (!g_controlsPage)
        return;

    // layout
    const float rowH = 32 * u;
    const int visible = 15;
    const float panelW = 900 * u, headerH = 104 * u, footerH = 96 * u;
    const float panelH = headerH + rowH * visible + footerH;
    const float px = (W - panelW) * 0.5f, py = std::max(4 * u, (H - panelH) * 0.5f);
    if (g_ctrlSel < g_ctrlScroll) g_ctrlScroll = g_ctrlSel;
    if (g_ctrlSel >= g_ctrlScroll + visible) g_ctrlScroll = g_ctrlSel - visible + 1;
    g_ctrlScroll = std::clamp(g_ctrlScroll, 0, rowCount - visible);

    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(0, 0, 0, 150));
    UiStyle::Panel(dl, ImVec2(px, py), ImVec2(px + panelW, py + panelH), u);
    {
        const char* title = "Controls";
        const float ts = g_fontTitle->FontSize;
        ImVec2 sz = g_fontTitle->CalcTextSizeA(ts, FLT_MAX, 0, title);
        TextShadow(dl, g_fontTitle, ts, ImVec2(px + (panelW - sz.x) * 0.5f, py + 14 * u), kTitle, title, u);
        const char* sub = "Keyboard and mouse (the controller keeps its buttons). Two keys per action.";
        ImVec2 ss = g_fontSmall->CalcTextSizeA(g_fontSmall->FontSize, FLT_MAX, 0, sub);
        dl->AddText(g_fontSmall, g_fontSmall->FontSize, ImVec2(px + (panelW - ss.x) * 0.5f, py + 66 * u), kHelp, sub);
    }
    const float rx0 = px + 30 * u, rx1 = px + panelW - 30 * u;
    const float col0 = rx1 - 2 * 210 * u - 10 * u, colW = 210 * u;
    for (int r = 0; r < visible; r++)
    {
        const int i = g_ctrlScroll + r;
        if (i >= rowCount) break;
        const float y0 = py + headerH + r * rowH, y1 = y0 + rowH - 3 * u;
        const bool inside = g_mouseActive && g_mouseX >= rx0 && g_mouseX <= rx1 && g_mouseY >= y0 && g_mouseY <= y1;
        if (inside && !g_ctrlCapturing)
        {
            g_ctrlSel = i;
            if (i < actionCount) g_ctrlCol = g_mouseX >= col0 + colW ? 1 : 0;
        }
        const bool sel = i == g_ctrlSel;
        const float fs = g_fontSmall->FontSize * 1.05f;
        const float ty = y0 + (rowH - 3 * u - fs) * 0.5f;
        if (i >= actionCount)
        {
            if (sel) UiStyle::Highlight(dl, ImVec2(rx0, y0), ImVec2(rx1, y1), u);
            const char* label = i == actionCount ? "Reset to Defaults" : "Back";
            ImVec2 sz = g_fontSmall->CalcTextSizeA(fs, FLT_MAX, 0, label);
            TextShadow(dl, g_fontSmall, fs, ImVec2(px + (panelW - sz.x) * 0.5f, ty), sel ? kValue : kText, label, u);
            if (inside && clicks && !g_ctrlCapturing) { clicks = 0; activate(i); if (!g_controlsPage) return; }
            continue;
        }
        if (sel)
            dl->AddRectFilled(ImVec2(rx0, y0), ImVec2(rx1, y1), IM_COL32(90, 30, 12, 160), 2 * u);
        TextShadow(dl, g_fontSmall, fs, ImVec2(rx0 + 12 * u, ty), kText, KbmInput::ActionName(KbmInput::Action(i)), u);
        for (int c = 0; c < 2; c++)
        {
            const float x0 = col0 + c * (colW + 10 * u), x1 = x0 + colW;
            const bool cellSel = sel && c == g_ctrlCol;
            if (cellSel)
                UiStyle::Highlight(dl, ImVec2(x0, y0 + 1 * u), ImVec2(x1, y1 - 1 * u), u);
            else
                dl->AddRect(ImVec2(x0, y0 + 1 * u), ImVec2(x1, y1 - 1 * u), kGoldDark, 2 * u, 0, 1.2f * u);
            std::string text = (cellSel && g_ctrlCapturing) ? std::string("Press a key...") : KbmInput::CodeName(KbmInput::GetBinding(KbmInput::Action(i), c));
            ImVec2 sz = g_fontSmall->CalcTextSizeA(fs, FLT_MAX, 0, text.c_str());
            TextShadow(dl, g_fontSmall, fs, ImVec2((x0 + x1 - sz.x) * 0.5f, ty), cellSel ? kValue : kText, text.c_str(), u);
        }
        if (inside && clicks && !g_ctrlCapturing) { clicks = 0; activate(i); }
    }
    // scroll bar
    {
        const float sx = rx1 + 10 * u, sy0 = py + headerH, sy1 = sy0 + visible * rowH;
        dl->AddRectFilled(ImVec2(sx, sy0), ImVec2(sx + 4 * u, sy1), IM_COL32(40, 30, 20, 255), 2 * u);
        const float t0 = float(g_ctrlScroll) / rowCount, t1 = float(g_ctrlScroll + visible) / rowCount;
        dl->AddRectFilled(ImVec2(sx, sy0 + (sy1 - sy0) * t0), ImVec2(sx + 4 * u, sy0 + (sy1 - sy0) * t1), kGold, 2 * u);
    }
    // footer
    const float fy = py + headerH + visible * rowH + 6 * u;
    dl->AddLine(ImVec2(px + 40 * u, fy), ImVec2(px + panelW - 40 * u, fy), kGoldDark, 1.5f * u);
    const float fs = g_fontSmall->FontSize;
    const char* help = g_ctrlCapturing ? "Press the new key or mouse button (wheel works too). Esc = cancel, Backspace / Delete = no key."
                                       : "Select a slot and press Cross / Enter / click to change it. Square = clear the slot.";
    dl->AddText(g_fontSmall, fs, ImVec2(px + 44 * u, fy + 8 * u), kHelp, help, nullptr, panelW - 88 * u);
    if (!g_status.empty() && now - g_statusTime < 6.0)
        dl->AddText(g_fontSmall, fs, ImVec2(px + 44 * u, fy + 34 * u), kStatus, g_status.c_str());
    float x = px + panelW - 40 * u;
    const float hy = py + panelH - 24 * u;
    UiStyle::Hint(dl, x, hy, 1, "Esc", "Back", u);
    UiStyle::Hint(dl, x, hy, 0, "Enter", "Change", u);
}

// =================================================================================================
// Step 9b: overlay frame = PC settings menu + name entry + achievements (list, toast) + test cursor.

float StartupCoverAlpha(); // kernel/debug_hooks.cpp (Step 17)
bool TitleMenuOnScreen();   // kernel/debug_hooks.cpp (Step 18)

// =================================================================================================
// Step 40: controller unplugged while playing

namespace
{
    std::atomic<int> g_padKey{ 0 };     // main thread -> render thread: 1 left, 2 right, 3 enter, 4 esc
    int g_padSel = 0;                   // 0 Continue, 1 Quit
    double g_padStatusTime = -100;
    uint16_t g_padPrevButtons = 0;

    void PadPromptActivate(int sel)
    {
        if (sel == 1)
        {
            LOGN("[controller] Quit chosen in the controller prompt");
            os::logger::Flush();
            std::_Exit(0);
        }
        if (hid::NoControllerConnected())
        {
            g_padStatusTime = Now();
            return;
        }
        LOGN("[controller] Continue: back to the game");
        g_padPrompt = false;
        SettingsMenu::BlockUntilRelease();
    }

    void DrawPadPrompt(ImDrawList* dl, float W, float H, float u, double now, const XAMINPUT_GAMEPAD& pad)
    {
        // input: keyboard (main thread) and, once one is plugged in again, the controller
        switch (g_padKey.exchange(0))
        {
        case 1: g_padSel = 0; break;
        case 2: g_padSel = 1; break;
        case 3: PadPromptActivate(g_padSel); break;
        case 4: g_padSel = 1; break;
        }
        const uint16_t pressed = pad.wButtons & ~g_padPrevButtons;
        g_padPrevButtons = pad.wButtons;
        if (pressed & XAMINPUT_GAMEPAD_DPAD_LEFT) g_padSel = 0;
        if (pressed & XAMINPUT_GAMEPAD_DPAD_RIGHT) g_padSel = 1;
        if (pressed & (XAMINPUT_GAMEPAD_A | XAMINPUT_GAMEPAD_START)) PadPromptActivate(g_padSel);
        if (!g_padPrompt)
            return;

        dl->AddRectFilled(ImVec2(-2, -2), ImVec2(W + 2, H + 2), IM_COL32(0, 0, 0, 150));
        const float pw = 600 * u, ph = 300 * u;
        const ImVec2 p0((W - pw) * 0.5f, (H - ph) * 0.5f), p1(p0.x + pw, p0.y + ph);
        UiStyle::Panel(dl, p0, p1, u);
        const char* title = "Controller";
        const ImVec2 ts = g_fontTitle->CalcTextSizeA(g_fontTitle->FontSize, FLT_MAX, 0, title);
        UiStyle::TextShadow(dl, g_fontTitle, g_fontTitle->FontSize, ImVec2((p0.x + p1.x - ts.x) * 0.5f, p0.y + 20 * u), UiStyle::Title, title, u);
        const bool connected = !hid::NoControllerConnected();
        const char* text = connected ? "Controller connected. Press Continue to go back to the game."
                                     : "Please plug in a controller to play.";
        const float x0 = p0.x + 40 * u, x1 = p1.x - 40 * u;
        UiStyle::TextShadow(dl, g_font, g_font->FontSize, ImVec2(x0, p0.y + 40 * u + ts.y), UiStyle::Text, text, u, x1 - x0);
        if (now - g_padStatusTime < 3.0)
        {
            const char* s = "No controller found yet.";
            const ImVec2 ss = g_fontSmall->CalcTextSizeA(g_fontSmall->FontSize, FLT_MAX, 0, s);
            dl->AddText(g_fontSmall, g_fontSmall->FontSize, ImVec2((p0.x + p1.x - ss.x) * 0.5f, p1.y - 104 * u), UiStyle::Status, s);
        }
        const float gap = 20 * u, bw = (x1 - x0 - gap) * 0.5f, by = p1.y - 76 * u, bh = 48 * u;
        const char* labels[] = { "Continue", "Quit" };
        for (int b = 0; b < 2; b++)
        {
            const ImVec2 b0(x0 + b * (bw + gap), by), b1(b0.x + bw, by + bh);
            if (b == g_padSel)
                UiStyle::Highlight(dl, b0, b1, u);
            else
            {
                dl->AddRectFilled(b0, b1, IM_COL32(30, 22, 15, 230), 2 * u);
                dl->AddRect(b0, b1, UiStyle::GoldDark, 2 * u, 0, 1.5f * u);
            }
            const ImVec2 ls = g_font->CalcTextSizeA(g_font->FontSize, FLT_MAX, 0, labels[b]);
            UiStyle::TextShadow(dl, g_font, g_font->FontSize, ImVec2((b0.x + b1.x - ls.x) * 0.5f, (b0.y + b1.y - ls.y) * 0.5f), UiStyle::Text, labels[b], u);
        }
    }
}

bool SettingsMenu::PadPromptActive()
{
    return g_padPrompt;
}

void SettingsMenu::OnPadPromptEvent(const SDL_Event& event)
{
    if (!g_padPrompt || event.type != SDL_KEYDOWN || event.key.repeat)
        return;
    switch (event.key.keysym.sym)
    {
    case SDLK_LEFT: case SDLK_UP: g_padKey = 1; break;
    case SDLK_RIGHT: case SDLK_DOWN: case SDLK_TAB: g_padKey = 2; break;
    case SDLK_RETURN: case SDLK_KP_ENTER: case SDLK_SPACE: g_padKey = 3; break;
    case SDLK_ESCAPE: g_padKey = 4; break;
    }
}

ImDrawData* SettingsMenu::Update(int canvasX, int canvasY, int canvasW, int canvasH){
    const double now = Now();
    KbmInput::SetCanvas(canvasX, canvasY, canvasW, canvasH);
    KbmInput::UpdateGlyphs();

    // Toggles: F1 (main thread), PS / Guide button (edge), --settings-menu.
    XAMINPUT_GAMEPAD pad;
    hid::GetRawPad(pad);
    static bool guideHeld = false;
    const bool guide = (pad.wButtons & hid::PAD_GUIDE) != 0;
    bool toggle = g_toggleRequest.exchange(false) || (guide && !guideHeld);
    guideHeld = guide;
    if (g_openAtStart.exchange(false))
        toggle = !g_open;
    if (toggle)
    {
        if (g_open) Close();
        else Open(false);
    }

    float cursorX = 0, cursorY = 0;
    const bool cursor = KbmInput::GetOverlayCursor(cursorX, cursorY);
    const bool text = TextEntry::IsOpen();
    const bool ach = Achievements::WantsDraw();
    const float cover = StartupCoverAlpha(); // Step 17: black at startup (kernel/debug_hooks.cpp)
    const bool credit = TitleMenuOnScreen(); // Step 18
    if (hid::NoControllerConnected() && !g_padPrompt.exchange(true))
    {
        LOGN("[controller] every controller unplugged: game paused, asking for one");
        g_padSel = 0;
        g_padPrevButtons = 0xFFFF;
        if (g_open)
            Close();
    }
    const bool padPrompt = g_padPrompt;
    if ((!g_open && !text && !ach && !cursor && cover <= 0.0f && !credit && !padPrompt) || canvasW <= 0 || canvasH <= 0)
        return nullptr;

    if (g_ctx == nullptr)
    {
        IMGUI_CHECKVERSION();
        g_ctx = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
    }
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO& io = ImGui::GetIO();
    const float W = float(canvasW), H = float(canvasH);
    const float u = H / 720.0f;
    io.DisplaySize = ImVec2(W, H);
    static double last = now;
    io.DeltaTime = float(std::clamp(now - last, 1e-4, 0.1));
    last = now;
    BuildFonts(u);

    ImGui::NewFrame();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    if (credit)
    {
        // Step 18: credit line, bottom right of the title screen (below the game's copyright line)
        const char* line = "XBOX 360 Recomp by r/evillurkz";
        const float fs = g_fontSmall->FontSize * 0.8f;
        const ImVec2 sz = g_fontSmall->CalcTextSizeA(fs, FLT_MAX, 0, line);
        UiStyle::TextShadow(dl, g_fontSmall, fs, ImVec2(W - sz.x - 6 * u, H - sz.y - 2 * u), IM_COL32(214, 196, 160, 230), line, u);
    }
    if (cover > 0.0f)
        dl->AddRectFilled(ImVec2(-2, -2), ImVec2(W + 2, H + 2), IM_COL32(0, 0, 0, int(cover * 255.0f + 0.5f)));
    // the game's own system UI first (name entry, achievements), our settings menu on top
    TextEntry::Draw(dl, W, H, u, now);
    Achievements::Draw(dl, W, H, u, now);
    if (g_open)
        DrawSettingsPanel(dl, W, H, u, now, pad, canvasX, canvasY);
    if (padPrompt)
        DrawPadPrompt(dl, W, H, u, now, pad);
    if (cursor)
    {
        // hidden test runs: draw the scripted mouse pointer so screenshots show where it is
        const float x = cursorX * W / 1280.0f, y = cursorY * H / 720.0f, s = 22 * u;
        const ImVec2 p[] = { ImVec2(x, y), ImVec2(x, y + s), ImVec2(x + s * 0.27f, y + s * 0.76f), ImVec2(x + s * 0.45f, y + s * 1.1f),
                             ImVec2(x + s * 0.58f, y + s * 1.03f), ImVec2(x + s * 0.42f, y + s * 0.7f), ImVec2(x + s * 0.72f, y + s * 0.7f) };
        dl->AddConvexPolyFilled(p, 3, IM_COL32(240, 196, 110, 255));
        dl->AddConcavePolyFilled(p, 7, IM_COL32(240, 196, 110, 255));
        dl->AddPolyline(p, 7, IM_COL32(40, 26, 12, 255), ImDrawFlags_Closed, 1.6f * u);
    }
    ImGui::Render();
    return ImGui::GetDrawData();
}

// =================================================================================================
// Step 9b: shared style (ui_style.h)

ImFont* UiStyle::Body() { return g_font; }
ImFont* UiStyle::Small() { return g_fontSmall; }
ImFont* UiStyle::Large() { return g_fontTitle; }

void UiStyle::TextShadow(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 col, const char* text, float u, float wrap)
{
    const float o = std::max(1.0f, 2.0f * u);
    dl->AddText(font, size, ImVec2(pos.x + o, pos.y + o), IM_COL32(0, 0, 0, 200), text, nullptr, wrap);
    dl->AddText(font, size, pos, col, text, nullptr, wrap);
}

void UiStyle::Gem(ImDrawList* dl, ImVec2 c, float r, ImU32 col) { ::Gem(dl, c, r, col); }

void UiStyle::Panel(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float u, float alpha)
{
    const int a = int(248 * alpha);
    dl->AddRectFilled(ImVec2(p0.x + 8 * u, p0.y + 10 * u), ImVec2(p1.x + 8 * u, p1.y + 10 * u), IM_COL32(0, 0, 0, int(120 * alpha)), 6 * u);
    dl->AddRectFilledMultiColor(p0, p1, IM_COL32(44, 32, 22, a), IM_COL32(44, 32, 22, a), IM_COL32(20, 14, 10, a), IM_COL32(20, 14, 10, a));
    dl->AddRect(p0, p1, kGoldDark, 0, 0, 4 * u);
    dl->AddRect(ImVec2(p0.x + 7 * u, p0.y + 7 * u), ImVec2(p1.x - 7 * u, p1.y - 7 * u), kGold, 0, 0, 1.5f * u);
    for (ImVec2 c : { p0, ImVec2(p1.x, p0.y), ImVec2(p0.x, p1.y), p1 })
        ::Gem(dl, c, 11 * u, kGold);
}

void UiStyle::Highlight(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float u)
{
    dl->AddRectFilledMultiColor(p0, p1, IM_COL32(150, 40, 16, 235), IM_COL32(200, 76, 20, 235), IM_COL32(120, 26, 10, 235), IM_COL32(90, 20, 8, 235));
    dl->AddRect(p0, p1, kGold, 2 * u, 0, 1.5f * u);
}

float UiStyle::PadGlyph(ImDrawList* dl, ImVec2 c, float r, int button, float u)
{
    if (button <= 1)
        return ::PadGlyph(dl, c, r, button == 0, u);
    const bool ps = Config::Buttons == Config::ButtonStyle::PlayStation;
    const float s = r * 0.5f, t = std::max(1.5f, 2.2f * u);
    if (button == 4)
    {
        dl->AddRectFilled(ImVec2(c.x - r * 1.2f, c.y - r * 0.7f), ImVec2(c.x + r * 1.2f, c.y + r * 0.7f), IM_COL32(30, 30, 34, 255), r * 0.7f);
        if (ps)
            for (int i = -1; i <= 1; i++)
                dl->AddLine(ImVec2(c.x - r * 0.45f, c.y + i * r * 0.3f), ImVec2(c.x + r * 0.45f, c.y + i * r * 0.3f), IM_COL32(236, 236, 240, 255), 1.2f * u);
        else
            dl->AddTriangleFilled(ImVec2(c.x - r * 0.3f, c.y - r * 0.4f), ImVec2(c.x + r * 0.45f, c.y), ImVec2(c.x - r * 0.3f, c.y + r * 0.4f), IM_COL32(236, 236, 240, 255));
        return r * 2.4f;
    }
    if (ps)
    {
        dl->AddCircleFilled(c, r, IM_COL32(30, 30, 34, 255), 24);
        dl->AddCircle(c, r, IM_COL32(150, 150, 160, 255), 24, 1.2f * u);
        if (button == 2)
            dl->AddRect(ImVec2(c.x - s * 0.9f, c.y - s * 0.9f), ImVec2(c.x + s * 0.9f, c.y + s * 0.9f), IM_COL32(232, 150, 216, 255), 0, 0, t);
        else
            dl->AddTriangle(ImVec2(c.x, c.y - s * 1.1f), ImVec2(c.x + s, c.y + s * 0.7f), ImVec2(c.x - s, c.y + s * 0.7f), IM_COL32(70, 226, 178, 255), t);
    }
    else
    {
        dl->AddCircleFilled(c, r, button == 2 ? IM_COL32(40, 90, 200, 255) : IM_COL32(220, 170, 30, 255), 24);
        const char* letter = button == 2 ? "X" : "Y";
        const float size = r * 1.4f;
        ImVec2 ts = g_font->CalcTextSizeA(size, FLT_MAX, 0, letter);
        dl->AddText(g_font, size, ImVec2(c.x - ts.x * 0.5f, c.y - ts.y * 0.5f), IM_COL32(255, 255, 255, 255), letter);
    }
    return r * 2;
}

float UiStyle::KeyCap(ImDrawList* dl, ImVec2 pos, float h, const char* text, float u)
{
    float width = 0;
    ::KeyCap(dl, pos, h, text, g_fontSmall->FontSize * 0.85f, u, width);
    return width;
}

void UiStyle::Hint(ImDrawList* dl, float& x, float y, int button, const char* keyText, const char* label, float u)
{
    const bool kbm = KbmInput::IsKeyboardMouseActive();
    if (kbm && keyText == nullptr)
        return;
    const float fs = g_fontSmall->FontSize;
    ImVec2 ls = g_fontSmall->CalcTextSizeA(fs, FLT_MAX, 0, label);
    x -= ls.x;
    dl->AddText(g_fontSmall, fs, ImVec2(x, y - ls.y * 0.5f), kText, label);
    x -= 8 * u;
    if (kbm)
    {
        const float h = 22 * u;
        ImVec2 ts = g_fontSmall->CalcTextSizeA(fs * 0.85f, FLT_MAX, 0, keyText);
        const float w = ts.x + 12 * u;
        x -= w;
        UiStyle::KeyCap(dl, ImVec2(x, y - h * 0.5f), h, keyText, u);
    }
    else
    {
        const float r = 11 * u;
        const float w = button == 4 ? r * 2.4f : r * 2;
        UiStyle::PadGlyph(dl, ImVec2(x - w * 0.5f, y), r, button, u);
        x -= w;
    }
    x -= 26 * u;
}

bool UiStyle::IconUV(int index, bool gray, ImVec2& uv0, ImVec2& uv1)
{
    if (index < 0 || index >= int(g_iconRects.size()))
        return false;
    const int id = gray ? g_iconRects[index].gray : g_iconRects[index].color;
    if (id < 0)
        return false;
    ImGuiIO& io = ImGui::GetIO();
    const ImFontAtlasCustomRect* r = io.Fonts->GetCustomRectByIndex(id);
    if (!r || io.Fonts->TexWidth <= 0 || io.Fonts->TexHeight <= 0)
        return false;
    uv0 = ImVec2(float(r->X) / io.Fonts->TexWidth, float(r->Y) / io.Fonts->TexHeight);
    uv1 = ImVec2(float(r->X + r->Width) / io.Fonts->TexWidth, float(r->Y + r->Height) / io.Fonts->TexHeight);
    return true;
}

ImTextureID UiStyle::AtlasTexture()
{
    return ImGui::GetIO().Fonts->TexID;
}

// =================================================================================================
// The game's Options menu: "Set Storage Device" (shown as "PC Settings") opens this menu.
//
// sub_8237FD30 is the Options menu's UI event handler (r3 = handler, r4 = event {+8 widget, +12 type};
// handler+40 = the options menu, menu+320 = the "Storage" button, see sub_82380xxx setup code). A
// click / Cross on Storage (type 5) normally sets a "select storage device" request that the game's
// storage state machine turns into XamShowDeviceSelectorUI. We open our menu instead and report the
// event as handled; everything else goes to the game.
PPC_FUNC_IMPL(__imp__sub_8237FD30);
PPC_FUNC(sub_8237FD30)
{
    const uint32_t handler = ctx.r3.u32, event = ctx.r4.u32;
    if (handler != 0 && event != 0)
    {
        const uint32_t widget = PPC_LOAD_U32(event + 8);
        const uint32_t type = PPC_LOAD_U32(event + 12);
        const uint32_t menu = PPC_LOAD_U32(handler + 40);
        if (type == 5 && widget != 0 && menu != 0 && widget == PPC_LOAD_U32(menu + 320))
        {
            SettingsMenu::Open(true);
            ctx.r3.u64 = 1;
            return;
        }
    }
    __imp__sub_8237FD30(ctx, base);
}
