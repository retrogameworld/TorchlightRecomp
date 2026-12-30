// Step 9b - mouse + keyboard play. See kbm_input.h.
#include <stdafx.h>
#include "kbm_input.h"
#include <SDL.h>
#include <hid/hid.h>
#include <hid/input_script.h>
#include <gpu/video.h>
#include <gpu/button_glyphs.h>
#include <user/config.h>
#include <user/paths.h>
#include <user/pc_overrides.h>
#include <ui/settings_menu.h>
#include <ui/text_entry.h>
#include <ui/achievements.h>
#include <os/logger.h>
#include <kernel/memory.h>
#include <hid/mouse_pick.h>
#include <sstream>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include <stb_truetype.h>

using KbmInput::Action;

namespace
{
    // ---------------------------------------------------------------------------------------------
    // Bindings
    struct ActionInfo { const char* name; const char* key; int def0, def1; };
    const ActionInfo kActions[] =
    {
        { "Move / Interact (Cross)", "move_interact", KbmInput::MOUSE_LEFT, SDL_SCANCODE_SPACE },
        { "Attack (Square)", "attack", SDL_SCANCODE_F, 0 },
        { "Skill on Circle", "skill_circle", KbmInput::MOUSE_RIGHT, SDL_SCANCODE_6 },
        { "Skill on Triangle", "skill_triangle", SDL_SCANCODE_3, 0 },
        { "Skill on L2", "skill_l2", SDL_SCANCODE_4, 0 },
        { "Skill on R2", "skill_r2", SDL_SCANCODE_5, SDL_SCANCODE_E }, // Step 12: E too (the menus show E on R2)
        { "Health Potion (L1)", "health_potion", SDL_SCANCODE_1, SDL_SCANCODE_Z },
        { "Mana Potion (R1)", "mana_potion", SDL_SCANCODE_2, SDL_SCANCODE_X },
        { "Stand Still (+ left mouse = attack)", "stand_still", SDL_SCANCODE_LSHIFT, SDL_SCANCODE_RSHIFT },
        { "Switch Skill Set", "switch_skill_set", SDL_SCANCODE_TAB, 0 },
        { "Automap", "automap", SDL_SCANCODE_A, SDL_SCANCODE_M },
        { "Inventory / Pet Bag", "inventory", SDL_SCANCODE_I, SDL_SCANCODE_P },
        { "Character / Journal (Stats)", "character", SDL_SCANCODE_C, SDL_SCANCODE_J },
        { "Skills", "skills", SDL_SCANCODE_S, 0 },
        { "Quests", "quests", SDL_SCANCODE_Q, SDL_SCANCODE_L },
        { "Pause Menu", "pause", SDL_SCANCODE_ESCAPE, 0 },
        { "Zoom In", "zoom_in", KbmInput::WHEEL_UP, SDL_SCANCODE_PAGEUP },
        { "Zoom Out", "zoom_out", KbmInput::WHEEL_DOWN, SDL_SCANCODE_PAGEDOWN },
        { "Walk Up", "move_up", SDL_SCANCODE_UP, 0 },
        { "Walk Down", "move_down", SDL_SCANCODE_DOWN, 0 },
        { "Walk Left", "move_left", SDL_SCANCODE_LEFT, 0 },
        { "Walk Right", "move_right", SDL_SCANCODE_RIGHT, 0 },
        { "Menu: Confirm (Cross)", "menu_confirm", SDL_SCANCODE_RETURN, SDL_SCANCODE_SPACE },
        { "Menu: Back (Circle)", "menu_back", SDL_SCANCODE_ESCAPE, SDL_SCANCODE_BACKSPACE },
        { "Menu: Previous Tab (L2)", "menu_prev_tab", SDL_SCANCODE_Q, 0 },
        { "Menu: Next Tab (R2)", "menu_next_tab", SDL_SCANCODE_E, 0 },
        { "Menu: Options Button", "menu_options", SDL_SCANCODE_TAB, 0 },
    };
    static_assert(std::size(kActions) == size_t(Action::Count));

    constexpr int kActionCount = int(Action::Count);
    std::mutex g_bindMutex;
    int g_bind[kActionCount][2];

    // Tunables (controls.txt): hero position on screen (1280x720 units), camera tilt, walk speed.
    float g_heroX = 640, g_heroY = 340, g_tilt = 0.75f, g_walkSpeed = 260.0f;


    bool IsBound(Action a, int code)
    {
        return code != 0 && (g_bind[int(a)][0] == code || g_bind[int(a)][1] == code);
    }

    // ---------------------------------------------------------------------------------------------
    // Input state
    struct Output
    {
        uint16_t buttons = 0;
        uint8_t lt = 0, rt = 0;
        float lsx = 0, lsy = 0, rsx = 0, rsy = 0;
        bool hasLs = false, hasRs = false;
        bool aim = false;      // turn towards the cursor while held (skills / attack)
        double since = 0;
        double turn = 0;       // Step 12f: aimed: seconds of turning before the button is pressed
    };
    struct Pulse { double t0, t1; Output out; };

    std::mutex g_mutex;
    bool g_physDown[700] = {};     // physical keys / mouse buttons (by code)
    bool g_scriptDown[700] = {};   // scripted
    std::unordered_map<int, Output> g_active; // code -> what its press produces until released
    std::vector<Pulse> g_pulses;
    float g_mouseX = -1, g_mouseY = -1;  // 1280x720 units
    bool g_mouseInside = false;
    bool g_mouseScript = false;
    double g_lastScriptMouse = -100;

    // left mouse gameplay state
    bool g_leftHeld = false;
    double g_leftPressTime = 0;
    bool g_leftStandStill = false;
    double g_nextLeftA = 0;
    float g_walkDirX = 0, g_walkDirY = 0;
    double g_walkUntil = 0;

    // Step 10: mouse picking (hid/mouse_pick.cpp) - serial numbers of presses / clicks / moves and the
    // stick the picked target asks for.
    uint32_t g_pressSerial = 0, g_menuClickSerial = 0, g_moveSerial = 0;
    bool g_pickStickOn = false;
    float g_pickStickX = 0, g_pickStickY = 0;

    std::atomic<double> g_lastKeystrokePoll{ -100.0 };
    std::atomic<bool> g_kbmActive{ false };
    std::atomic<int> g_canvasX{ 0 }, g_canvasY{ 0 }, g_canvasW{ 1280 }, g_canvasH{ 720 };

    // overlay mouse / text
    KbmInput::MouseState g_overlayMouse;
    std::vector<KbmInput::TextEvent> g_textEvents;
    std::atomic<bool> g_textCapture{ false };

    // capture
    std::atomic<bool> g_capturing{ false };
    std::atomic<int> g_captured{ 0 };
    std::atomic<bool> g_hasCaptured{ false };

    double Now() { return InputScript::Now(); }

    bool OverlayOpen()
    {
        return SettingsMenu::IsOpen() || TextEntry::IsOpen() || Achievements::IsListOpen();
    }

    int16_t Axis(float v) { return int16_t(std::clamp(v, -1.0f, 1.0f) * 32767.0f); }

    void SetKbmActive(bool on, const char* why)
    {
        if (g_kbmActive.exchange(on) != on)
            LOGFN("[input] last input: {} ({})", on ? "keyboard / mouse" : "controller", why);
    }

    // Direction from the hero to the cursor as a stick vector (camera tilt corrected). Returns the
    // distance in 1280x720 units.
    float CursorStick(float& sx, float& sy)
    {
        const float dx = g_mouseX - g_heroX, dy = g_mouseY - g_heroY;
        const float dist = std::sqrt(dx * dx + dy * dy);
        const float gx = dx, gy = -dy / g_tilt;
        const float len = std::sqrt(gx * gx + gy * gy);
        if (len < 1e-3f) { sx = sy = 0; return dist; }
        sx = gx / len;
        sy = gy / len;
        return dist;
    }

    void AddPulse(double t0, double t1, const Output& o)
    {
        g_pulses.push_back({ t0, t1, o });
    }

    Output Buttons(uint16_t b) { Output o; o.buttons = b; return o; }

    // Opening a tab of the submenu (Inventory, Stats, Skills, Quest - it always opens on Inventory).
    void Macro(int rightSteps, int leftSteps)
    {
        const double t = Now();
        AddPulse(t, t + 0.12, Buttons(XAMINPUT_GAMEPAD_BACK));
        double s = t + 0.45;
        for (int i = 0; i < rightSteps; i++, s += 0.3) { Output o; o.rt = 255; AddPulse(s, s + 0.12, o); }
        for (int i = 0; i < leftSteps; i++, s += 0.3) { Output o; o.lt = 255; AddPulse(s, s + 0.12, o); }
    }

    // What pressing `code` does right now (mode decided at the press, kept until release).
    void Press(int code)
    {
        const double now = Now();
        const bool menu = KbmInput::IsMenuMode();
        const bool overlay = OverlayOpen();
        Output o;
        o.since = now;

        // Wheel steps: zoom in gameplay, D-pad in menus.
        if (code == KbmInput::WHEEL_UP || code == KbmInput::WHEEL_DOWN)
        {
            if (overlay)
                return;
            const bool up = code == KbmInput::WHEEL_UP;
            if (menu)
                AddPulse(now, now + 0.08, Buttons(up ? XAMINPUT_GAMEPAD_DPAD_UP : XAMINPUT_GAMEPAD_DPAD_DOWN));
            else if (IsBound(Action::ZoomIn, code) || IsBound(Action::ZoomOut, code))
            {
                Output z; z.hasRs = true; z.rsy = IsBound(Action::ZoomIn, code) ? 1.0f : -1.0f;
                AddPulse(now, now + 0.07, z);
            }
            return;
        }

        if (overlay)
        {
            // Settings menu / achievement list: keyboard navigation only (the text entry has its own input).
            if (IsBound(Action::MenuConfirm, code)) o.buttons |= XAMINPUT_GAMEPAD_A;
            else if (IsBound(Action::MenuBack, code)) o.buttons |= XAMINPUT_GAMEPAD_B;
            else if (IsBound(Action::MoveUp, code)) o.buttons |= XAMINPUT_GAMEPAD_DPAD_UP;
            else if (IsBound(Action::MoveDown, code)) o.buttons |= XAMINPUT_GAMEPAD_DPAD_DOWN;
            else if (IsBound(Action::MoveLeft, code)) o.buttons |= XAMINPUT_GAMEPAD_DPAD_LEFT;
            else if (IsBound(Action::MoveRight, code)) o.buttons |= XAMINPUT_GAMEPAD_DPAD_RIGHT;
            if (o.buttons && code < KbmInput::MOUSE_LEFT)
                g_active[code] = o;
            return;
        }

        if (menu)
        {
            // Step 10: a left click in the game's menus goes to the button under the cursor (mouse_pick.cpp
            // moves the menu focus there and presses Cross); before, Cross hit whatever button had the focus.
            if (code == KbmInput::MOUSE_LEFT && MousePick::IsAlive()) { g_menuClickSerial++; return; }
            if (code == KbmInput::MOUSE_LEFT) o.buttons = XAMINPUT_GAMEPAD_A;
            else if (code == KbmInput::MOUSE_RIGHT) o.buttons = XAMINPUT_GAMEPAD_B;
            else if (IsBound(Action::MenuConfirm, code)) o.buttons = XAMINPUT_GAMEPAD_A;
            else if (IsBound(Action::MenuBack, code)) o.buttons = XAMINPUT_GAMEPAD_B;
            else if (IsBound(Action::MenuPrevTab, code)) o.lt = 255;
            else if (IsBound(Action::MenuNextTab, code)) o.rt = 255;
            else if (IsBound(Action::MenuOptions, code)) o.buttons = XAMINPUT_GAMEPAD_START;
            else if (IsBound(Action::MoveUp, code) || IsBound(Action::ZoomIn, code)) o.buttons = XAMINPUT_GAMEPAD_DPAD_UP;
            else if (IsBound(Action::MoveDown, code) || IsBound(Action::ZoomOut, code)) o.buttons = XAMINPUT_GAMEPAD_DPAD_DOWN;
            else if (IsBound(Action::MoveLeft, code)) o.buttons = XAMINPUT_GAMEPAD_DPAD_LEFT;
            else if (IsBound(Action::MoveRight, code)) o.buttons = XAMINPUT_GAMEPAD_DPAD_RIGHT;
            else if (IsBound(Action::Inventory, code) || IsBound(Action::Character, code) || IsBound(Action::Skills, code) ||
                     IsBound(Action::Quests, code) || IsBound(Action::Pause, code))
                o.buttons = XAMINPUT_GAMEPAD_B; // the same key closes the screen again (PC behaviour)
            else if (IsBound(Action::MoveInteract, code)) o.buttons = XAMINPUT_GAMEPAD_A;
            else if (IsBound(Action::Attack, code)) o.buttons = XAMINPUT_GAMEPAD_X;
            else if (IsBound(Action::Skill1, code)) o.buttons = XAMINPUT_GAMEPAD_Y;
            else if (IsBound(Action::Skill4, code)) o.buttons = XAMINPUT_GAMEPAD_B;
            else if (IsBound(Action::Skill2, code)) o.lt = 255;
            else if (IsBound(Action::Skill3, code)) o.rt = 255;
            else if (IsBound(Action::HealthPotion, code)) o.buttons = XAMINPUT_GAMEPAD_LEFT_SHOULDER;
            else if (IsBound(Action::ManaPotion, code)) o.buttons = XAMINPUT_GAMEPAD_RIGHT_SHOULDER;
            else if (IsBound(Action::SwitchSkillSet, code)) o.buttons = XAMINPUT_GAMEPAD_DPAD_DOWN;
            else if (IsBound(Action::Automap, code)) o.buttons = XAMINPUT_GAMEPAD_RIGHT_THUMB;
            if (o.buttons || o.lt || o.rt)
                g_active[code] = o;
            return;
        }

        // ---- gameplay ----
        if (IsBound(Action::MoveInteract, code))
        {
            if (code >= KbmInput::MOUSE_LEFT && code <= KbmInput::MOUSE_X2)
            {
                // mouse: walk towards the cursor; Cross when the cursor is next to the hero
                g_leftHeld = true;
                g_leftPressTime = now;
                g_walkUntil = 0;
                g_pressSerial++;
                bool shift = false;
                for (int k = 0; k < 2; k++)
                {
                    const int s = g_bind[int(Action::StandStill)][k];
                    if (s > 0 && s < 700 && (g_physDown[s] || g_scriptDown[s])) shift = true;
                }
                g_leftStandStill = shift;
                if (shift)
                {
                    o.buttons = XAMINPUT_GAMEPAD_X;
                    o.aim = true;
                    g_active[code] = o;
                    return;
                }
                float sx, sy;
                const float dist = g_mouseInside ? CursorStick(sx, sy) : 0.0f;
                if (dist < 110.0f)
                {
                    AddPulse(now + 0.04, now + 0.16, Buttons(XAMINPUT_GAMEPAD_A));
                    g_nextLeftA = now + 0.45;
                }
                else
                {
                    g_nextLeftA = now + 1e9;
                }
                g_active[code] = o; // (stick computed in Apply)
                return;
            }
            o.buttons = XAMINPUT_GAMEPAD_A;
        }
        else if (IsBound(Action::Attack, code)) { o.buttons = XAMINPUT_GAMEPAD_X; o.aim = true; }
        else if (IsBound(Action::Skill4, code)) { o.buttons = XAMINPUT_GAMEPAD_B; o.aim = true; }
        else if (IsBound(Action::Skill1, code)) { o.buttons = XAMINPUT_GAMEPAD_Y; o.aim = true; }
        else if (IsBound(Action::Skill2, code)) { o.lt = 255; o.aim = true; }
        else if (IsBound(Action::Skill3, code)) { o.rt = 255; o.aim = true; }
        else if (IsBound(Action::HealthPotion, code)) o.buttons = XAMINPUT_GAMEPAD_LEFT_SHOULDER;
        else if (IsBound(Action::ManaPotion, code)) o.buttons = XAMINPUT_GAMEPAD_RIGHT_SHOULDER;
        else if (IsBound(Action::SwitchSkillSet, code)) o.buttons = XAMINPUT_GAMEPAD_DPAD_DOWN;
        else if (IsBound(Action::Automap, code)) o.buttons = XAMINPUT_GAMEPAD_RIGHT_THUMB;
        else if (IsBound(Action::Pause, code)) o.buttons = XAMINPUT_GAMEPAD_START;
        else if (IsBound(Action::Inventory, code)) { Macro(0, 0); return; }
        else if (IsBound(Action::Character, code)) { Macro(1, 0); return; }
        else if (IsBound(Action::Skills, code)) { Macro(2, 0); return; }
        else if (IsBound(Action::Quests, code)) { Macro(0, 1); return; }
        else if (IsBound(Action::ZoomIn, code)) { o.hasRs = true; o.rsy = 1.0f; AddPulse(now, now + 0.07, o); return; }
        else if (IsBound(Action::ZoomOut, code)) { o.hasRs = true; o.rsy = -1.0f; AddPulse(now, now + 0.07, o); return; }
        else if (IsBound(Action::MoveUp, code)) { o.hasLs = true; o.lsy = 1; }
        else if (IsBound(Action::MoveDown, code)) { o.hasLs = true; o.lsy = -1; }
        else if (IsBound(Action::MoveLeft, code)) { o.hasLs = true; o.lsx = -1; }
        else if (IsBound(Action::MoveRight, code)) { o.hasLs = true; o.lsx = 1; }
        else if (IsBound(Action::StandStill, code)) return;
        else return;
        if (o.aim)
            o.turn = g_mouseInside ? MousePick::AimTurnTime(g_mouseX, g_mouseY) : 0.0; // Step 12f
        g_active[code] = o;
    }

    void Release(int code)
    {
        const double now = Now();
        if (g_leftHeld && IsBound(Action::MoveInteract, code) && code >= KbmInput::MOUSE_LEFT)
        {
            g_leftHeld = false;
            // A short click far from the hero: keep walking to the clicked spot (the camera follows the
            // hero, so the spot is reached after about distance / walk speed).
            if (!g_leftStandStill && now - g_leftPressTime < 0.3 && g_mouseInside && !KbmInput::IsMenuMode() && !MousePick::HasTarget())
            {
                float sx, sy;
                const float dist = CursorStick(sx, sy);
                if (dist >= 110.0f)
                {
                    g_walkDirX = sx;
                    g_walkDirY = sy;
                    g_walkUntil = g_leftPressTime + std::min(2.5, double(dist) / g_walkSpeed);

                }
            }
        }
        // Step 12f: a quick tap of an aimed key (released while still turning) still fires after the turn
        if (auto it = g_active.find(code); it != g_active.end() && it->second.aim && now - it->second.since < it->second.turn)
            AddPulse(now, it->second.since + it->second.turn + 0.12, it->second);
        g_active.erase(code);
    }

    void SetDown(int code, bool down, bool script)
    {
        if (code <= 0 || code >= 700)
            return;
        bool& slot = script ? g_scriptDown[code] : g_physDown[code];
        if (slot == down)
            return;
        const bool wasDown = g_physDown[code] || g_scriptDown[code];
        slot = down;
        const bool isDown = g_physDown[code] || g_scriptDown[code];
        if (isDown && !wasDown) Press(code);
        else if (!isDown && wasDown) Release(code);
    }

    void ReleaseAllPhysical()
    {
        for (int c = 1; c < 700; c++)
            if (g_physDown[c])
                SetDown(c, false, false);
    }

    void WindowToGame(float wx, float wy, float& gx, float& gy)
    {
        const float cw = float(std::max(1, g_canvasW.load())), ch = float(std::max(1, g_canvasH.load()));
        gx = (wx - float(g_canvasX.load())) * 1280.0f / cw;
        gy = (wy - float(g_canvasY.load())) * 720.0f / ch;
    }

    void MouseMoved(float gx, float gy, bool script)
    {
        if (gx != g_mouseX || gy != g_mouseY) g_moveSerial++;
        g_mouseX = gx;
        g_mouseY = gy;
        g_mouseInside = gx >= 0 && gy >= 0 && gx <= 1280 && gy <= 720;
        g_mouseScript = script;
        if (script) g_lastScriptMouse = Now();
        g_overlayMouse.x = gx;
        g_overlayMouse.y = gy;
        g_overlayMouse.moved = true;
    }

    void MouseButton(int code, bool down, bool script)
    {
        if (down && OverlayOpen())
        {
            if (code == KbmInput::MOUSE_LEFT) g_overlayMouse.leftClicks++;
            else if (code == KbmInput::MOUSE_RIGHT) g_overlayMouse.rightClicks++;
        }
        SetDown(code, down, script);
    }

    void Wheel(float steps, bool script)
    {
        if (OverlayOpen())
        {
            g_overlayMouse.wheel += steps;
            return;
        }
        const int code = steps > 0 ? KbmInput::WHEEL_UP : KbmInput::WHEEL_DOWN;
        const int n = std::clamp(int(std::round(std::abs(steps))), 1, 6);
        const double now = Now();
        // queue the steps after the ones still pending, 0.1 s apart (a fast spin = several steps)
        double start = now;
        for (auto& p : g_pulses)
            start = std::max(start, p.t1 + 0.03);
        start = std::min(start, now + 0.6);
        for (int i = 0; i < n; i++)
        {
            const double t = start + 0.1 * i;
            if (KbmInput::IsMenuMode())
                AddPulse(t, t + 0.08, Buttons(code == KbmInput::WHEEL_UP ? XAMINPUT_GAMEPAD_DPAD_UP : XAMINPUT_GAMEPAD_DPAD_DOWN));
            else if (IsBound(Action::ZoomIn, code) || IsBound(Action::ZoomOut, code))
            {
                Output z; z.hasRs = true; z.rsy = IsBound(Action::ZoomIn, code) ? 1.0f : -1.0f;
                AddPulse(t, t + 0.07, z);
            }
        }
    }

    // ---------------------------------------------------------------------------------------------
    // Glyph labels (which key each pad button picture shows)
    struct GlyphState { bool kbm = false; bool menu = false; };
    std::mutex g_glyphMutex;
    GlyphState g_glyphApplied;
    std::array<int, 10> g_glyphCodes{};
    bool g_glyphPainterOn = false;
    double g_menuSince = 0;
    bool g_menuStable = false;

    std::array<int, 10> GlyphCodes(bool menu)
    {
        std::lock_guard lock(g_bindMutex);
        auto b = [](Action a) { return g_bind[int(a)][0] ? g_bind[int(a)][0] : g_bind[int(a)][1]; };
        // ButtonGlyphs kinds: Cross, Circle, Square, Triangle, L1, R1, L2, R2, Options, Create
        if (menu)
            return { KbmInput::MOUSE_LEFT, b(Action::MenuBack), b(Action::Attack), b(Action::Skill1), b(Action::HealthPotion), b(Action::ManaPotion),
                     b(Action::MenuPrevTab), b(Action::MenuNextTab), b(Action::MenuOptions), b(Action::Inventory) };
        return { b(Action::MoveInteract), b(Action::Skill4), b(Action::Attack), b(Action::Skill1), b(Action::HealthPotion), b(Action::ManaPotion),
                 b(Action::Skill2), b(Action::Skill3), b(Action::Pause), b(Action::Inventory) };
    }

    // ---------------------------------------------------------------------------------------------
    // Key cap painter (our own drawing; text with the game's own menu font read from pak.zip)
    std::vector<uint8_t> g_fontData;
    stbtt_fontinfo g_fontInfo;
    bool g_fontTried = false, g_fontOk = false;

    bool EnsureFont()
    {
        if (!g_fontTried)
        {
            g_fontTried = true;
            if (PcOverrides::ReadZipEntry(Config::GamePath / "pak.zip", "media/UI/BRLNSDB.TTF", g_fontData) &&
                stbtt_InitFont(&g_fontInfo, g_fontData.data(), stbtt_GetFontOffsetForIndex(g_fontData.data(), 0)))
                g_fontOk = true;
            else
                LOGFN_WARNING("[input] key cap font not available (key pictures without text)");
        }
        return g_fontOk;
    }

    struct Rgba { float r, g, b, a; };
    void Blend(float* px, int cw, int chh, int x, int y, Rgba c, float cov)
    {
        if (x < 0 || y < 0 || x >= cw || y >= chh || cov <= 0)
            return;
        float* d = &px[(size_t(y) * cw + x) * 4];
        const float sa = std::clamp(c.a * cov, 0.0f, 1.0f), da = d[3], oa = sa + da * (1 - sa);
        if (oa <= 0) return;
        d[0] = (c.r * sa + d[0] * da * (1 - sa)) / oa;
        d[1] = (c.g * sa + d[1] * da * (1 - sa)) / oa;
        d[2] = (c.b * sa + d[2] * da * (1 - sa)) / oa;
        d[3] = oa;
    }
    float SdRoundRect(float x, float y, float cx, float cy, float hw, float hh, float r)
    {
        r = std::min({ r, hw, hh });
        const float qx = std::abs(x - cx) - (hw - r), qy = std::abs(y - cy) - (hh - r);
        return std::sqrt(std::max(qx, 0.0f) * std::max(qx, 0.0f) + std::max(qy, 0.0f) * std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - r;
    }
    template<typename F> void FillSdf(float* px, int cw, int chh, int x0, int y0, int x1, int y1, F sdf, Rgba c)
    {
        for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++)
                Blend(px, cw, chh, x, y, c, std::clamp(0.5f - sdf(x + 0.5f, y + 0.5f), 0.0f, 1.0f));
    }
    Rgba C(int r, int g, int b, float a = 1) { return { r / 255.0f, g / 255.0f, b / 255.0f, a }; }

    void DrawText(float* px, int cw, int chh, float cx, float cy, float maxW, float maxH, const std::string& text, Rgba col)
    {
        if (!EnsureFont() || text.empty())
            return;
        float size = maxH;
        float scale = 0, width = 0;
        for (int iter = 0; iter < 8; iter++)
        {
            scale = stbtt_ScaleForPixelHeight(&g_fontInfo, size);
            width = 0;
            for (char ch : text)
            {
                int adv, lsb;
                stbtt_GetCodepointHMetrics(&g_fontInfo, (unsigned char)ch, &adv, &lsb);
                width += adv * scale;
            }
            if (width <= maxW || size < 6) break;
            size *= std::max(0.6f, maxW / width);
        }
        int asc, desc, gap;
        stbtt_GetFontVMetrics(&g_fontInfo, &asc, &desc, &gap);
        // vertical centre on the cap height (about 0.7 of the ascent)
        const float baseline = cy + asc * scale * 0.36f;
        float pen = cx - width * 0.5f;
        for (char ch : text)
        {
            int adv, lsb;
            stbtt_GetCodepointHMetrics(&g_fontInfo, (unsigned char)ch, &adv, &lsb);
            int x0, y0, x1, y1;
            const float shiftX = pen - std::floor(pen);
            stbtt_GetCodepointBitmapBoxSubpixel(&g_fontInfo, (unsigned char)ch, scale, scale, shiftX, 0, &x0, &y0, &x1, &y1);
            const int bw = x1 - x0, bh = y1 - y0;
            if (bw > 0 && bh > 0)
            {
                std::vector<uint8_t> bmp(size_t(bw) * bh);
                stbtt_MakeCodepointBitmapSubpixel(&g_fontInfo, bmp.data(), bw, bh, bw, scale, scale, shiftX, 0, (unsigned char)ch);
                const int ox = int(std::floor(pen)) + x0, oy = int(std::round(baseline)) + y0;
                for (int y = 0; y < bh; y++)
                    for (int x = 0; x < bw; x++)
                        Blend(px, cw, chh, ox + x, oy + y, col, bmp[size_t(y) * bw + x] / 255.0f);
            }
            pen += adv * scale;
        }
    }

    std::string ShortName(int code)
    {
        switch (code)
        {
        case SDL_SCANCODE_ESCAPE: return "Esc";
        case SDL_SCANCODE_RETURN: return "Enter";
        case SDL_SCANCODE_BACKSPACE: return "Bksp";
        case SDL_SCANCODE_SPACE: return "Space";
        case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: return "Shift";
        case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL: return "Ctrl";
        case SDL_SCANCODE_LALT: case SDL_SCANCODE_RALT: return "Alt";
        case SDL_SCANCODE_PAGEUP: return "PgUp";
        case SDL_SCANCODE_PAGEDOWN: return "PgDn";
        case SDL_SCANCODE_DELETE: return "Del";
        case SDL_SCANCODE_INSERT: return "Ins";
        case SDL_SCANCODE_CAPSLOCK: return "Caps";
        case SDL_SCANCODE_UP: return "Up";
        case SDL_SCANCODE_DOWN: return "Down";
        case SDL_SCANCODE_LEFT: return "Left";
        case SDL_SCANCODE_RIGHT: return "Right";
        default: break;
        }
        if (code > 0 && code < 512)
        {
            const char* n = SDL_GetScancodeName(SDL_Scancode(code));
            return n && *n ? n : "?";
        }
        return "?";
    }

    // Mouse picture: body + the pressed button in the game's orange.
    void DrawMouse(float* px, int cw, int chh, int x, int y, int w, int h, int code)
    {
        const float s = std::min(float(w), float(h));
        const float bw = s * 0.62f, bh = s * 0.9f;
        const float cx = x + w * 0.5f, cy = y + h * 0.5f;
        const float l = cx - bw * 0.5f, t = cy - bh * 0.5f;
        auto body = [&](float px_, float py_) { return SdRoundRect(px_, py_, cx, cy, bw * 0.5f, bh * 0.5f, bw * 0.48f); };
        FillSdf(px, cw, chh, x, y, x + w, y + h, body, C(214, 168, 86));
        FillSdf(px, cw, chh, x, y, x + w, y + h, [&](float a, float b) { return body(a, b) + 1.1f; }, C(44, 32, 22));
        // pressed button quadrant
        const bool left = code == KbmInput::MOUSE_LEFT, right = code == KbmInput::MOUSE_RIGHT;
        const float midY = t + bh * 0.42f;
        if (left || right)
        {
            FillSdf(px, cw, chh, x, y, x + w, y + h, [&](float a, float b)
            {
                const float inside = body(a, b) + 1.6f;
                const float half = left ? (a - (cx - 0.6f)) : ((cx + 0.6f) - a);
                const float top = b - midY;
                return std::max({ inside, half, top });
            }, C(236, 110, 30));
        }
        // split lines
        FillSdf(px, cw, chh, x, y, x + w, y + h, [&](float a, float b) { return std::max(std::abs(a - cx) - 0.45f, std::max(b - midY, (t + 1.5f) - b)); }, C(214, 168, 86));
        FillSdf(px, cw, chh, x, y, x + w, y + h, [&](float a, float b) { return std::max(std::abs(b - midY) - 0.45f, body(a, b) + 1.0f); }, C(214, 168, 86));
        if (code == KbmInput::MOUSE_MIDDLE || code == KbmInput::WHEEL_UP || code == KbmInput::WHEEL_DOWN)
            FillSdf(px, cw, chh, x, y, x + w, y + h, [&](float a, float b) { return SdRoundRect(a, b, cx, t + bh * 0.25f, 0.9f, bh * 0.12f, 0.9f); }, C(236, 110, 30));
        (void)l;
    }

    void DrawKeyCap(float* px, int cw, int chh, int x, int y, int w, int h, int code, int kind)
    {
        float x0 = float(x) + 0.5f, y0 = float(y) + 0.5f, x1 = float(x + w) - 0.5f, y1 = float(y + h) - 0.5f;
        if (kind == 6 || kind == 7) // trigger rectangles are tall: use a square cap in their middle
        {
            const float cyy = (y0 + y1) * 0.5f, half = (x1 - x0) * 0.5f;
            y0 = cyy - half; y1 = cyy + half;
        }
        const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, hw = (x1 - x0) * 0.5f, hh = (y1 - y0) * 0.5f;
        const float r = std::min(hw, hh) * 0.35f;
        FillSdf(px, cw, chh, x, y, x + w, y + h, [&](float a, float b) { return SdRoundRect(a, b, cx, cy, hw, hh, r); }, C(214, 168, 86));
        for (int yy = y; yy < y + h; yy++)
            for (int xx = x; xx < x + w; xx++)
            {
                const float t = std::clamp((yy + 0.5f - y0) / std::max(1.0f, y1 - y0), 0.0f, 1.0f);
                const Rgba top = C(70, 52, 34), bottom = C(28, 20, 14);
                const Rgba c = { top.r + (bottom.r - top.r) * t, top.g + (bottom.g - top.g) * t, top.b + (bottom.b - top.b) * t, 1 };
                Blend(px, cw, chh, xx, yy, c, std::clamp(0.5f - (SdRoundRect(xx + 0.5f, yy + 0.5f, cx, cy, hw - 1.3f, hh - 1.3f, r - 1.0f)), 0.0f, 1.0f));
            }
        const std::string text = ShortName(code);
        const float maxH = std::min(hh * 2 * (text.size() <= 1 ? 0.78f : 0.62f), 26.0f);
        DrawText(px, cw, chh, cx, cy, hw * 2 - 3.0f, maxH, text, C(250, 236, 200));
    }
}

// =================================================================================================
// Bindings

const char* KbmInput::ActionName(Action a) { return kActions[int(a)].name; }
const char* KbmInput::ActionKey(Action a) { return kActions[int(a)].key; }

std::string KbmInput::CodeName(int code)
{
    switch (code)
    {
    case 0: return "none";
    case MOUSE_LEFT: return "Left Mouse";
    case MOUSE_RIGHT: return "Right Mouse";
    case MOUSE_MIDDLE: return "Middle Mouse";
    case MOUSE_X1: return "Mouse 4";
    case MOUSE_X2: return "Mouse 5";
    case WHEEL_UP: return "Wheel Up";
    case WHEEL_DOWN: return "Wheel Down";
    default: break;
    }
    if (code > 0 && code < 512)
    {
        const char* n = SDL_GetScancodeName(SDL_Scancode(code));
        if (n && *n) return n;
    }
    return fmt::format("Key {}", code);
}

int KbmInput::ParseKeyName(const std::string& name)
{
    std::string n;
    for (char c : name) if (c != ' ' && c != '_') n += char(tolower((unsigned char)c));
    static const std::pair<const char*, int> special[] =
    {
        { "leftmouse", MOUSE_LEFT }, { "mouseleft", MOUSE_LEFT }, { "lmb", MOUSE_LEFT },
        { "rightmouse", MOUSE_RIGHT }, { "mouseright", MOUSE_RIGHT }, { "rmb", MOUSE_RIGHT },
        { "middlemouse", MOUSE_MIDDLE }, { "mousemiddle", MOUSE_MIDDLE }, { "mmb", MOUSE_MIDDLE },
        { "mouse4", MOUSE_X1 }, { "mouse5", MOUSE_X2 }, { "wheelup", WHEEL_UP }, { "wheeldown", WHEEL_DOWN },
        { "esc", SDL_SCANCODE_ESCAPE }, { "enter", SDL_SCANCODE_RETURN }, { "shift", SDL_SCANCODE_LSHIFT },
        { "ctrl", SDL_SCANCODE_LCTRL }, { "alt", SDL_SCANCODE_LALT }, { "pgup", SDL_SCANCODE_PAGEUP }, { "pgdn", SDL_SCANCODE_PAGEDOWN },
        { "none", 0 },
    };
    for (auto& [s, c] : special)
        if (n == s) return c;
    for (int c = 1; c < 512; c++)
    {
        const char* sn = SDL_GetScancodeName(SDL_Scancode(c));
        if (!sn || !*sn) continue;
        std::string m;
        for (const char* p = sn; *p; p++) if (*p != ' ' && *p != '_') m += char(tolower((unsigned char)*p));
        if (m == n) return c;
    }
    return -1;
}

int KbmInput::GetBinding(Action a, int slot)
{
    std::lock_guard lock(g_bindMutex);
    return g_bind[int(a)][slot & 1];
}

void KbmInput::SetBinding(Action a, int slot, int code)
{
    {
        std::lock_guard lock(g_bindMutex);
        g_bind[int(a)][slot & 1] = code;
    }
    std::lock_guard lock(g_glyphMutex);
    g_glyphCodes = {}; // repaint at the next UpdateGlyphs
}

void KbmInput::ResetBindings()
{
    std::lock_guard lock(g_bindMutex);
    for (int i = 0; i < kActionCount; i++)
    {
        g_bind[i][0] = kActions[i].def0;
        g_bind[i][1] = kActions[i].def1;
    }
}

static std::filesystem::path ControlsPath() { return GetUserPath() / "controls.txt"; }

void KbmInput::LoadBindings()
{
    ResetBindings();
    ButtonGlyphs::SetKeyPainter(&KbmInput::PaintGlyph);
    std::ifstream in(ControlsPath());
    if (!in)
    {
        LOGFN("[input] controls: defaults ({} not found)", (const char*)ControlsPath().u8string().c_str());
        return;
    }
    std::string line;
    int n = 0;
    while (std::getline(in, line))
    {
        if (auto h = line.find('#'); h != std::string::npos) line.resize(h);
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        auto trim = [](std::string s) { while (!s.empty() && isspace((unsigned char)s.front())) s.erase(0, 1); while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back(); return s; };
        const std::string key = trim(line.substr(0, eq)), value = trim(line.substr(eq + 1));
        if (key == "hero_x") { g_heroX = float(atof(value.c_str())); continue; }
        if (key == "hero_y") { g_heroY = float(atof(value.c_str())); continue; }
        if (key == "camera_tilt") { g_tilt = std::clamp(float(atof(value.c_str())), 0.3f, 1.0f); continue; }
        if (key == "walk_speed") { g_walkSpeed = std::max(50.0f, float(atof(value.c_str()))); continue; }
        for (int i = 0; i < kActionCount; i++)
        {
            if (key != kActions[i].key) continue;
            std::string a = value, b;
            if (auto comma = value.find(','); comma != std::string::npos) { a = trim(value.substr(0, comma)); b = trim(value.substr(comma + 1)); }
            const int ca = ParseKeyName(a), cb = b.empty() ? 0 : ParseKeyName(b);
            std::lock_guard lock(g_bindMutex);
            if (ca >= 0) g_bind[i][0] = ca;
            if (cb >= 0) g_bind[i][1] = cb;
            n++;
        }
    }
    LOGFN("[input] controls: {} bindings from {}", n, (const char*)ControlsPath().u8string().c_str());
}

void KbmInput::SaveBindings()
{
    std::error_code ec;
    std::filesystem::create_directories(GetUserPath(), ec);
    std::ofstream out(ControlsPath(), std::ios::trunc);
    if (!out)
    {
        LOGFN_WARNING("[input] could not write {}", (const char*)ControlsPath().u8string().c_str());
        return;
    }
    out << "# Torchlight Recomp keyboard / mouse controls (PC Settings -> Controls). Two keys per action.\n";
    out << "# Names: SDL key names (A, 1, Escape, Left Shift, Page Up, ...) or Left Mouse, Right Mouse, Middle Mouse,\n";
    out << "# Mouse 4, Mouse 5, Wheel Up, Wheel Down, none.\n";
    std::lock_guard lock(g_bindMutex);
    for (int i = 0; i < kActionCount; i++)
        out << kActions[i].key << " = " << CodeName(g_bind[i][0]) << ", " << CodeName(g_bind[i][1]) << "\n";
    out << "# Click-to-move tuning: hero position on screen (1280x720 units), camera tilt (screen / ground), walk speed (units/s)\n";
    out << fmt::format("hero_x = {}\nhero_y = {}\ncamera_tilt = {}\nwalk_speed = {}\n", g_heroX, g_heroY, g_tilt, g_walkSpeed);
    LOGFN("[input] controls saved to {}", (const char*)ControlsPath().u8string().c_str());
}

// =================================================================================================
// Events

static SDL_Cursor* g_cursor = nullptr;

static void CreateCursor()
{
    static bool tried = false;
    if (tried) return;
    tried = true;
    int dw = 1920;
    SDL_DisplayMode mode;
    if (SDL_GetDesktopDisplayMode(0, &mode) == 0) dw = mode.w;
    const int S = dw >= 3000 ? 48 : 32;
    SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, S, S, 32, SDL_PIXELFORMAT_RGBA32);
    if (!s) return;
    std::vector<float> px(size_t(S) * S * 4, 0.0f);
    const float k = S / 32.0f;
    // Torchlight-style pointer: gold arrow with a dark outline and a warm gradient.
    auto arrowSdf = [&](float x, float y)
    {
        // polygon (in 32x32 units): tip (2,2), (2,26), (8.5,20), (13,29.5), (17,27.5), (12.5,18.5), (21,18.5)
        const float P[][2] = { { 2, 2 }, { 2, 26 }, { 8.5f, 20 }, { 13, 29.5f }, { 17, 27.5f }, { 12.5f, 18.5f }, { 21, 18.5f } };
        const int n = 7;
        x /= k; y /= k;
        float d = 1e9f; bool inside = false;
        for (int i = 0, j = n - 1; i < n; j = i++)
        {
            const float ax = P[j][0], ay = P[j][1], bx = P[i][0], by = P[i][1];
            const float ex = bx - ax, ey = by - ay, wx = x - ax, wy = y - ay;
            const float t = std::clamp((wx * ex + wy * ey) / (ex * ex + ey * ey), 0.0f, 1.0f);
            const float qx = wx - ex * t, qy = wy - ey * t;
            d = std::min(d, std::sqrt(qx * qx + qy * qy));
            if (((ay > y) != (by > y)) && (x < (bx - ax) * (y - ay) / (by - ay) + ax)) inside = !inside;
        }
        return (inside ? -d : d) * k;
    };
    for (int y = 0; y < S; y++)
        for (int x = 0; x < S; x++)
        {
            const float d = arrowSdf(x + 0.5f, y + 0.5f);
            const float outer = std::clamp(0.5f - (d - 1.6f * k), 0.0f, 1.0f);
            const float inner = std::clamp(0.5f - (d + 0.4f * k), 0.0f, 1.0f);
            const float t = std::clamp((x + y) / (1.4f * S), 0.0f, 1.0f);
            const float r = (255 - 60 * t) / 255.0f, g = (214 - 90 * t) / 255.0f, b = (120 - 80 * t) / 255.0f;
            float* p = &px[(size_t(y) * S + x) * 4];
            // outline (dark brown) under the gold body
            p[0] = 0.16f * (1 - inner) + r * inner;
            p[1] = 0.10f * (1 - inner) + g * inner;
            p[2] = 0.05f * (1 - inner) + b * inner;
            p[3] = std::max(outer, inner);
        }
    auto* dst = (uint8_t*)s->pixels;
    for (int y = 0; y < S; y++)
        for (int x = 0; x < S; x++)
            for (int c = 0; c < 4; c++)
                dst[y * s->pitch + x * 4 + c] = uint8_t(std::clamp(px[(size_t(y) * S + x) * 4 + c], 0.0f, 1.0f) * 255.0f + 0.5f);
    g_cursor = SDL_CreateColorCursor(s, int(2 * k), int(2 * k));
    SDL_FreeSurface(s);
    if (g_cursor)
        SDL_SetCursor(g_cursor);
}

void KbmInput::OnSDLEvent(const SDL_Event& event)
{
    if (!Config::KeyboardMouse)
        return; // Step 13: controller only (keyboard_mouse = false)
    std::lock_guard lock(g_mutex);
    // Step 12c: events pushed by a test run (PushReal*) count like a real keyboard / mouse
    uint32_t windowId = 0;
    switch (event.type)
    {
    case SDL_KEYDOWN: case SDL_KEYUP: windowId = event.key.windowID; break;
    case SDL_TEXTINPUT: windowId = event.text.windowID; break;
    case SDL_MOUSEMOTION: windowId = event.motion.windowID; break;
    case SDL_MOUSEBUTTONDOWN: case SDL_MOUSEBUTTONUP: windowId = event.button.windowID; break;
    case SDL_MOUSEWHEEL: windowId = event.wheel.windowID; break;
    }
    const bool scriptMode = InputScript::IsActive() && windowId != KbmInput::kInjectedWindowId;
    switch (event.type)
    {
    case SDL_KEYDOWN:
    case SDL_KEYUP:
    {
        if (scriptMode) break; // tests: only scripted input counts
        const int code = event.key.keysym.scancode;
        const bool down = event.type == SDL_KEYDOWN;
        if (down)
            SetKbmActive(true, "key");
        if (down && g_capturing)
        {
            g_captured = code == SDL_SCANCODE_ESCAPE ? -1 : code;
            g_hasCaptured = true;
            g_capturing = false;
            break;
        }
        if (g_textCapture)
        {
            if (down)
            {
                KbmInput::TextEvent e;
                switch (code)
                {
                case SDL_SCANCODE_BACKSPACE: e.key = EditKey::Backspace; break;
                case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: e.key = EditKey::Enter; break;
                case SDL_SCANCODE_ESCAPE: e.key = EditKey::Escape; break;
                case SDL_SCANCODE_LEFT: e.key = EditKey::Left; break;
                case SDL_SCANCODE_RIGHT: e.key = EditKey::Right; break;
                case SDL_SCANCODE_DELETE: e.key = EditKey::Delete; break;
                case SDL_SCANCODE_HOME: e.key = EditKey::Home; break;
                case SDL_SCANCODE_END: e.key = EditKey::End; break;
                default: break;
                }
                if (e.key != EditKey::None)
                    g_textEvents.push_back(e);
            }
            g_physDown[code < 700 ? code : 0] = false;
            break;
        }
        if (event.key.repeat)
            break;
        if (code == SDL_SCANCODE_F1)
            break; // PC settings menu (main.cpp)
        SetDown(code, down, false);
        break;
    }
    case SDL_TEXTINPUT:
        if (!scriptMode && g_textCapture)
            g_textEvents.push_back({ std::string(event.text.text), EditKey::None });
        break;
    case SDL_MOUSEMOTION:
    {
        if (scriptMode) break;
        CreateCursor();
        float gx, gy;
        WindowToGame(float(event.motion.x), float(event.motion.y), gx, gy);
        if (std::abs(event.motion.xrel) + std::abs(event.motion.yrel) > 2)
            SetKbmActive(true, "mouse");
        MouseMoved(gx, gy, false);
        break;
    }
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP:
    {
        if (scriptMode) break;
        CreateCursor();
        float gx, gy;
        WindowToGame(float(event.button.x), float(event.button.y), gx, gy);
        MouseMoved(gx, gy, false);
        int code = 0;
        switch (event.button.button)
        {
        case SDL_BUTTON_LEFT: code = MOUSE_LEFT; break;
        case SDL_BUTTON_RIGHT: code = MOUSE_RIGHT; break;
        case SDL_BUTTON_MIDDLE: code = MOUSE_MIDDLE; break;
        case SDL_BUTTON_X1: code = MOUSE_X1; break;
        case SDL_BUTTON_X2: code = MOUSE_X2; break;
        }
        const bool down = event.type == SDL_MOUSEBUTTONDOWN;
        if (down) SetKbmActive(true, "mouse button");
        if (down && g_capturing && code)
        {
            g_captured = code;
            g_hasCaptured = true;
            g_capturing = false;
            break;
        }
        if (SettingsMenu::IsOpen())
            break; // the settings menu reads the mouse itself
        MouseButton(code, down, false);
        break;
    }
    case SDL_MOUSEWHEEL:
    {
        if (scriptMode || event.wheel.y == 0) break;
        SetKbmActive(true, "mouse wheel");
        if (g_capturing)
        {
            g_captured = event.wheel.y > 0 ? WHEEL_UP : WHEEL_DOWN;
            g_hasCaptured = true;
            g_capturing = false;
            break;
        }
        if (SettingsMenu::IsOpen())
            break;
        Wheel(float(event.wheel.y), false);
        break;
    }
    case SDL_WINDOWEVENT:
        if (event.window.event == SDL_WINDOWEVENT_FOCUS_LOST)
            ReleaseAllPhysical();
        else if (event.window.event == SDL_WINDOWEVENT_LEAVE)
            g_mouseInside = false;
        break;
    }
}

// =================================================================================================
// Pad output

void KbmInput::Apply(XAMINPUT_GAMEPAD& pad)
{
    if (!Config::KeyboardMouse)
        return; // Step 13: controller only
    std::lock_guard lock(g_mutex);
    const double now = Now();
    if (g_textCapture)
        return;
    const bool overlay = OverlayOpen();

    float lsx = 0, lsy = 0, rsx = 0, rsy = 0;
    bool hasLs = false, hasRs = false;
    uint16_t buttons = 0;
    uint8_t lt = 0, rt = 0;
    bool aim = false;
    double aimUntil = 0;

    auto add = [&](const Output& o)
    {
        // Step 12f: an aimed skill / attack key first turns the hero towards the cursor (stick, below) and
        // only then presses its button, so the skill goes where the mouse points, not where he faced.
        const bool turning = o.aim && !IsMenuMode() && now - o.since < o.turn;
        if (!turning)
        {
            buttons |= o.buttons;
            lt = std::max(lt, o.lt);
            rt = std::max(rt, o.rt);
        }
        if (o.hasLs) { lsx += o.lsx; lsy += o.lsy; hasLs = true; }
        if (o.hasRs) { rsx += o.rsx; rsy += o.rsy; hasRs = true; }
        if (o.aim) { aim = true; aimUntil = std::max(aimUntil, o.since + o.turn); }
    };
    for (auto& [code, o] : g_active)
        add(o);
    std::erase_if(g_pulses, [&](const Pulse& p) { return now >= p.t1; });
    for (auto& p : g_pulses)
        if (now >= p.t0)
            add(p.out);

    const bool picked = MousePick::HasTarget() && !IsMenuMode(); // Step 12e: never push the pick stick in menus
    if (picked)
    {
        g_walkUntil = 0;
        if (g_pickStickOn) { lsx += g_pickStickX; lsy += g_pickStickY; hasLs = true; }
    }
    static const bool debug = getenv("TL_MOUSE_DEBUG") != nullptr;
    static double lastDebug = 0;
    if (debug && g_leftHeld && now - lastDebug > 0.25)
    {
        lastDebug = now;
        LOGFN("[input] left held: picked {} menu {} inside {} standstill {} cursor {:.0f},{:.0f} overlay {}", picked, IsMenuMode(),
            g_mouseInside, g_leftStandStill, g_mouseX, g_mouseY, overlay);
    }
    if (!overlay && !IsMenuMode() && g_mouseInside)
    {
        float sx, sy;
        const float dist = CursorStick(sx, sy);
        if (picked)
        {
            // the picked monster / NPC drives the hero (mouse_pick.cpp)
        }
        else if (g_leftHeld && !g_leftStandStill)
        {
            const float mag = std::clamp((dist - 12.0f) / 50.0f, 0.0f, 1.0f);
            if (mag > 0) { lsx += sx * mag; lsy += sy * mag; hasLs = true; }
            // holding next to the hero (e.g. on a monster): keep pressing Cross (attack / pick up)
            if (dist < 110.0f && now - g_leftPressTime > 0.3)
            {
                if (now >= g_nextLeftA)
                    g_nextLeftA = now + 0.4;
                if (g_nextLeftA - now > 0.28)
                    buttons |= XAMINPUT_GAMEPAD_A;
            }
        }
        else if (aim && now < aimUntil)
        {
            // turn towards the cursor for a moment before the skill / attack fires
            // Step 12f: 0.6 (0.45 and below do not turn the hero at all; 0.6 turns as fast as 1.0 with a
            // smaller step)
            lsx += sx * 0.6f; lsy += sy * 0.6f; hasLs = true;
        }
    }
    if (!overlay && !g_leftHeld && now < g_walkUntil)
    {
        lsx += g_walkDirX; lsy += g_walkDirY; hasLs = true;
    }

    if (overlay)
    {
        // only menu navigation reaches the overlays (through hid::GetRawPad)
        buttons &= XAMINPUT_GAMEPAD_A | XAMINPUT_GAMEPAD_B | XAMINPUT_GAMEPAD_DPAD_UP | XAMINPUT_GAMEPAD_DPAD_DOWN | XAMINPUT_GAMEPAD_DPAD_LEFT | XAMINPUT_GAMEPAD_DPAD_RIGHT;
        lt = rt = 0;
        hasLs = hasRs = false;
    }

    pad.wButtons |= buttons;
    pad.bLeftTrigger = std::max(pad.bLeftTrigger, lt);
    pad.bRightTrigger = std::max(pad.bRightTrigger, rt);
    if (hasLs)
    {
        const float len = std::sqrt(lsx * lsx + lsy * lsy);
        if (len > 1.0f) { lsx /= len; lsy /= len; }
        pad.sThumbLX = Axis(float(pad.sThumbLX) / 32767.0f + lsx);
        pad.sThumbLY = Axis(float(pad.sThumbLY) / 32767.0f + lsy);
    }
    if (hasRs)
    {
        pad.sThumbRX = Axis(float(pad.sThumbRX) / 32767.0f + rsx);
        pad.sThumbRY = Axis(float(pad.sThumbRY) / 32767.0f + rsy);
    }
}

KbmInput::PickInput KbmInput::GetPickInput()
{
    std::lock_guard lock(g_mutex);
    PickInput p;
    p.x = g_mouseX; p.y = g_mouseY;
    p.inside = g_mouseInside;
    p.leftHeld = g_leftHeld;
    p.standStill = g_leftStandStill;
    p.pressSerial = g_pressSerial;
    p.menuClickSerial = g_menuClickSerial;
    p.moveSerial = g_moveSerial;
    return p;
}

void KbmInput::PickStick(bool on, float lsx, float lsy)
{
    std::lock_guard lock(g_mutex);
    g_pickStickOn = on;
    g_pickStickX = lsx;
    g_pickStickY = lsy;
}

void KbmInput::PickPulse(uint16_t buttons, double delay, double duration, float lsx, float lsy, bool stick)
{
    std::lock_guard lock(g_mutex);
    const double now = Now();
    Output o;
    o.buttons = buttons;
    o.since = now;
    if (stick) { o.hasLs = true; o.lsx = lsx; o.lsy = lsy; }
    AddPulse(now + delay, now + delay + duration, o);
}

void KbmInput::NoteKeystrokePoll()
{
    g_lastKeystrokePoll = Now();
}

// The game's own "a menu has the input" flag. Found by comparing guest memory snapshots in gameplay
// and in the inventory / pause menu / stats tab (src/tools/input_scripts/memdiff.py): a byte at +0x104
// of the object the global pointer at 0x83506798 points to is 1 while a menu is open, 0 in gameplay
// (also with the automap shown). (The game reads keystrokes every frame in gameplay too, so
// XamInputGetKeystrokeEx calls are no signal.) The front end (title, main menu, character creation)
// does not set that flag: there the global at 0x835594B4 points to the front-end menu object (it is 0
// in the game world - checked: title, main menu, character creation, after Exit to Title / Continue).
bool KbmInput::IsMenuMode()
{
    if (g_memory.base == nullptr)
        return true;
    if (*reinterpret_cast<const uint32_t*>(g_memory.Translate(0x835594B4)) != 0)
        return true; // front end
    const uint32_t object = ByteSwap(*reinterpret_cast<const uint32_t*>(g_memory.Translate(0x83506798)));
    if (object < 0x00020000 || object >= 0xC0000000)
        return true;
    if (*reinterpret_cast<const uint8_t*>(g_memory.Translate(object + 0x104)) != 0)
        return true;
    // Step 10: the dialog-style menus do not set that flag (NPC quest dialog, tips, death / resurrect,
    // waypoint, cinematic, message boxes, game save). They are CSubMenu objects at game+932..+980
    // (game = *(0x835594F8); COptionsMenu, CSettingsMenuXenon, ..., CDieMenu +956, CWaypointMenu +960,
    // CQuestDialogMenu +964, CCinematicMenu +968, CModalMenu +972, CTipMenu +976, CGameSaveMenuXenon +980)
    // and byte +24 of each is 1 while it is open (guest memory diffs, dialog closed / open).
    const uint32_t game = ByteSwap(*reinterpret_cast<const uint32_t*>(g_memory.Translate(0x835594F8)));
    if (game >= 0x40000000 && game < 0x50000000)
    {
        for (uint32_t off = 932; off <= 980; off += 4)
        {
            const uint32_t menu = ByteSwap(*reinterpret_cast<const uint32_t*>(g_memory.Translate(game + off)));
            if (menu >= 0x40000000 && menu < 0x50000000 && *reinterpret_cast<const uint8_t*>(g_memory.Translate(menu + 24)) != 0)
                return true;
        }
        // Step 11: the town vendor screens did not set either flag (the merchant counted as gameplay until the
        // pad moved inside it, so a mouse click on a vendor NPC sent Square = "Buy" 0.45 s later). The "Xenon"
        // menus at game+912..+928 / +984 / +988 (CInventoryMenuXenon, CStatsMenuXenon, CMerchantMenuXenon,
        // CEnchantMenuXenon, CStashMenuXenon, CSkillMenuXenon, CQuestMenuXenon; RTTI names) have their own
        // open flag at byte +212 (guest memory diffs: 1 while the merchant is open, 0 for all of them in gameplay).
        static constexpr uint32_t kXenonMenus[] = { 912, 916, 920, 924, 928, 984, 988 };
        for (uint32_t off : kXenonMenus)
        {
            const uint32_t menu = ByteSwap(*reinterpret_cast<const uint32_t*>(g_memory.Translate(game + off)));
            if (menu >= 0x40000000 && menu < 0x50000000 && *reinterpret_cast<const uint8_t*>(g_memory.Translate(menu + 212)) != 0)
                return true;
        }
    }
    return false;
}

void KbmInput::NoteControllerUsed()
{
    SetKbmActive(false, "pad");
}

bool KbmInput::IsKeyboardMouseActive()
{
    return Config::KeyboardMouse && g_kbmActive;
}

void KbmInput::SetCanvas(int x, int y, int w, int h)
{
    g_canvasX = x; g_canvasY = y; g_canvasW = w; g_canvasH = h;
}

void KbmInput::UpdateGlyphs()
{
    const double now = Now();
    const bool menuNow = IsMenuMode();
    if (menuNow != g_menuStable)
    {
        if (g_menuSince == 0) g_menuSince = now;
        if (now - g_menuSince > 0.2) { g_menuStable = menuNow; g_menuSince = 0; LOGFN("[input] {} mode", menuNow ? "menu" : "gameplay"); }
    }
    else
    {
        g_menuSince = 0;
    }

    const bool kbm = g_kbmActive;
    const auto codes = GlyphCodes(g_menuStable);
    bool changed = false;
    {
        std::lock_guard lock(g_glyphMutex);
        if (kbm != g_glyphPainterOn || (kbm && codes != g_glyphCodes))
        {
            g_glyphPainterOn = kbm;
            g_glyphCodes = codes;
            changed = true;
        }
    }
    if (changed)
    {
        Video::ReloadButtonGlyphs();
        LOGFN("[input] button pictures: {}", kbm ? (g_menuStable ? "keyboard / mouse (menu)" : "keyboard / mouse (gameplay)") : "controller");
    }
}

bool KbmInput::GetOverlayCursor(float& x, float& y)
{
    std::lock_guard lock(g_mutex);
    if (!g_mouseScript || Now() - g_lastScriptMouse > 30.0 || !g_mouseInside)
        return false;
    x = g_mouseX;
    y = g_mouseY;
    return true;
}

KbmInput::MouseState KbmInput::TakeOverlayMouse()
{
    std::lock_guard lock(g_mutex);
    MouseState m = g_overlayMouse;
    g_overlayMouse.leftClicks = g_overlayMouse.rightClicks = 0;
    g_overlayMouse.wheel = 0;
    g_overlayMouse.moved = false;
    return m;
}

std::vector<KbmInput::TextEvent> KbmInput::TakeTextEvents()
{
    std::lock_guard lock(g_mutex);
    std::vector<TextEvent> r;
    r.swap(g_textEvents);
    return r;
}

void KbmInput::SetTextCapture(bool on)
{
    std::lock_guard lock(g_mutex);
    if (on && !g_textCapture)
    {
        // keys held when the box opened must not stay pressed in the game
        for (int c = 1; c < 700; c++) { g_physDown[c] = false; g_scriptDown[c] = false; }
        g_active.clear();
        g_pulses.clear();
        g_leftHeld = false;
        g_textEvents.clear();
    }
    g_textCapture = on;
}

void KbmInput::BeginCapture()
{
    g_hasCaptured = false;
    g_capturing = true;
}

bool KbmInput::IsCapturing() { return g_capturing; }

bool KbmInput::TakeCapturedCode(int& code)
{
    if (!g_hasCaptured.exchange(false))
        return false;
    code = g_captured;
    return true;
}

// =================================================================================================
// Scripts

void KbmInput::ScriptKey(int code, bool down)
{
    if (code == SDL_SCANCODE_F1)
    {
        if (down) SettingsMenu::Toggle(); // like main.cpp does for the real F1 key
        return;
    }
    std::lock_guard lock(g_mutex);
    if (down) SetKbmActive(true, "script key");
    if (down && g_capturing)
    {
        g_captured = code == SDL_SCANCODE_ESCAPE ? -1 : code;
        g_hasCaptured = true;
        g_capturing = false;
        return;
    }
    if (g_textCapture)
    {
        if (!down) return;
        TextEvent e;
        switch (code)
        {
        case SDL_SCANCODE_BACKSPACE: e.key = EditKey::Backspace; break;
        case SDL_SCANCODE_RETURN: e.key = EditKey::Enter; break;
        case SDL_SCANCODE_ESCAPE: e.key = EditKey::Escape; break;
        case SDL_SCANCODE_LEFT: e.key = EditKey::Left; break;
        case SDL_SCANCODE_RIGHT: e.key = EditKey::Right; break;
        case SDL_SCANCODE_DELETE: e.key = EditKey::Delete; break;
        default: return;
        }
        g_textEvents.push_back(e);
        return;
    }
    if (code >= MOUSE_LEFT && code <= MOUSE_X2)
    {
        MouseButton(code, down, true);
        return;
    }
    SetDown(code, down, true);
}

void KbmInput::ScriptMouseMove(float x, float y)
{
    std::lock_guard lock(g_mutex);
    SetKbmActive(true, "script mouse");
    MouseMoved(x, y, true);
}

void KbmInput::ScriptMouseButton(int button, bool down)
{
    std::lock_guard lock(g_mutex);
    if (down) SetKbmActive(true, "script mouse button");
    if (down && g_capturing)
    {
        g_captured = button;
        g_hasCaptured = true;
        g_capturing = false;
        return;
    }
    MouseButton(button, down, true);
}

void KbmInput::ScriptWheel(float steps)
{
    std::lock_guard lock(g_mutex);
    SetKbmActive(true, "script wheel");
    Wheel(steps, true);
}

void KbmInput::ScriptText(const std::string& utf8)
{
    std::lock_guard lock(g_mutex);
    SetKbmActive(true, "script text");
    if (g_textCapture)
        g_textEvents.push_back({ utf8, EditKey::None });
}

// Step 12c: real SDL events for test runs (see kbm_input.h). Window pixels = inverse of WindowToGame.
static float g_realX = 640, g_realY = 360; // last pushed position (window pixels)

static void GameToWindow(float gx, float gy, float& wx, float& wy)
{
    const float cw = float(std::max(1, g_canvasW.load())), ch = float(std::max(1, g_canvasH.load()));
    wx = gx * cw / 1280.0f + float(g_canvasX.load());
    wy = gy * ch / 720.0f + float(g_canvasY.load());
}

void KbmInput::PushRealMouseMove(float x, float y)
{
    float wx, wy;
    GameToWindow(x, y, wx, wy);
    SDL_Event e{};
    e.type = SDL_MOUSEMOTION;
    e.motion.windowID = kInjectedWindowId;
    e.motion.timestamp = SDL_GetTicks();
    e.motion.x = int(wx); e.motion.y = int(wy);
    e.motion.xrel = int(wx - g_realX); e.motion.yrel = int(wy - g_realY);
    g_realX = wx; g_realY = wy;
    SDL_PushEvent(&e);
}

void KbmInput::PushRealMouseButton(int button, bool down, float x, float y)
{
    float wx, wy;
    GameToWindow(x, y, wx, wy);
    g_realX = wx; g_realY = wy;
    SDL_Event e{};
    e.type = down ? SDL_MOUSEBUTTONDOWN : SDL_MOUSEBUTTONUP;
    e.button.windowID = kInjectedWindowId;
    e.button.timestamp = SDL_GetTicks();
    e.button.button = uint8_t(button == MOUSE_RIGHT ? SDL_BUTTON_RIGHT : button == MOUSE_MIDDLE ? SDL_BUTTON_MIDDLE : SDL_BUTTON_LEFT);
    e.button.state = down ? SDL_PRESSED : SDL_RELEASED;
    e.button.clicks = 1;
    e.button.x = int(wx); e.button.y = int(wy);
    SDL_PushEvent(&e);
}

void KbmInput::PushRealKey(int scancode, bool down)
{
    SDL_Event e{};
    e.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    e.key.windowID = kInjectedWindowId;
    e.key.timestamp = SDL_GetTicks();
    e.key.state = down ? SDL_PRESSED : SDL_RELEASED;
    e.key.keysym.scancode = SDL_Scancode(scancode);
    e.key.keysym.sym = SDL_GetKeyFromScancode(SDL_Scancode(scancode));
    SDL_PushEvent(&e);
}

void KbmInput::PushRealText(const std::string& utf8)
{
    SDL_Event e{};
    e.type = SDL_TEXTINPUT;
    e.text.windowID = kInjectedWindowId;
    e.text.timestamp = SDL_GetTicks();
    strncpy(e.text.text, utf8.c_str(), sizeof(e.text.text) - 1);
    SDL_PushEvent(&e);
}

void KbmInput::PushRealWheel(float steps)
{
    SDL_Event e{};
    e.type = SDL_MOUSEWHEEL;
    e.wheel.windowID = kInjectedWindowId;
    e.wheel.timestamp = SDL_GetTicks();
    e.wheel.y = int(steps);
    SDL_PushEvent(&e);
}

// =================================================================================================
// Glyph painter (called by ButtonGlyphs::Patch while it repaints the game's UI atlases)

bool KbmInput::PaintGlyph(int kind, float* px, int canvasW, int canvasH, int x, int y, int w, int h)
{
    int code = 0;
    {
        std::lock_guard lock(g_glyphMutex);
        if (!g_glyphPainterOn || kind < 0 || kind >= 10)
            return false;
        code = g_glyphCodes[kind];
    }
    if (code == 0)
        return false;
    // clear the rectangle
    for (int yy = std::max(0, y); yy < std::min(canvasH, y + h); yy++)
        std::fill_n(&px[(size_t(yy) * canvasW + std::max(0, x)) * 4], size_t(std::max(0, std::min(canvasW, x + w) - std::max(0, x))) * 4, 0.0f);
    if (code >= MOUSE_LEFT)
        DrawMouse(px, canvasW, canvasH, x, y, w, h, code);
    else
        DrawKeyCap(px, canvasW, canvasH, x, y, w, h, code, kind);
    return true;
}
