#pragma once

// Step 9b - mouse + keyboard play on top of the console game.
//
// Torchlight XBLA only knows the Xbox 360 pad. This module turns the PC controls of Torchlight (2009,
// Windows) into pad input for pad 0 (merged by hid::GetRawPad):
//  * Gameplay: left mouse = walk towards the cursor (hold) / walk to the clicked spot (click) and
//    Cross (interact / pick up / attack what is in front); Shift + left mouse = stand still and attack
//    (Square) towards the cursor; right mouse = the skill on Circle; keys 1/2 = health / mana potion,
//    3/4/5 = the skills on Triangle / L2 / R2, F = attack, Tab = switch skill set, A or M = automap,
//    I / P = inventory (pet bag), C / J = character + journal (Stats tab), S = skills, Q = quests, Esc = pause menu,
//    mouse wheel / PageUp / PageDown = zoom, arrows = walk.
//  * Menus (the game reads keystrokes, e.g. the title screen, inventory, dialogs): left click = Cross,
//    right click / Esc / Backspace = Circle, wheel / arrows = D-pad, Enter / Space = Cross,
//    Q / E = previous / next tab (L2 / R2), Tab = Options button.
// Every binding can be changed in PC Settings -> Controls; they are stored in <user>/controls.txt.
// The input source used last (keyboard/mouse or a controller) decides which button pictures the game
// shows (ButtonGlyphs key-cap painter). Nothing here is Windows-only (SDL2 scancodes and events);
// touch input for Android can feed the same functions (ScriptMouse-style positions in 1280x720 units).

union SDL_Event;
struct ImDrawList;

namespace KbmInput
{
    // Rebindable actions (order = Controls page order).
    enum class Action : int
    {
        MoveInteract,   // Cross + walk (mouse) / Cross (key)
        Attack,         // Square
        Skill4,         // Circle skill (right mouse)
        Skill1,         // Triangle skill
        Skill2,         // L2 skill
        Skill3,         // R2 skill
        HealthPotion,   // L1
        ManaPotion,     // R1
        StandStill,     // modifier: attack in place
        SwitchSkillSet, // D-pad down
        Automap,        // R3
        Inventory,      // Back
        Character,      // Back + R2 (Stats tab)
        Skills,         // Back + R2 R2 (Skills tab)
        Quests,         // Back + L2 (Quest tab)
        Pause,          // Start
        ZoomIn,         // right stick up (short)
        ZoomOut,        // right stick down (short)
        MoveUp, MoveDown, MoveLeft, MoveRight, // left stick
        MenuConfirm,    // menus: Cross
        MenuBack,       // menus: Circle
        MenuPrevTab,    // menus: L2
        MenuNextTab,    // menus: R2
        MenuOptions,    // menus: Start
        Count
    };

    // Binding codes: SDL scancodes (1..511) or the mouse codes below; 0 = none.
    enum : int
    {
        MOUSE_LEFT = 600, MOUSE_RIGHT, MOUSE_MIDDLE, MOUSE_X1, MOUSE_X2, WHEEL_UP, WHEEL_DOWN,
    };

    const char* ActionName(Action a);      // shown on the Controls page
    const char* ActionKey(Action a);       // key in controls.txt
    std::string CodeName(int code);        // "Left Mouse", "F", "Escape", ...
    int GetBinding(Action a, int slot);    // slot 0 / 1
    void SetBinding(Action a, int slot, int code);
    void ResetBindings();
    void LoadBindings();                   // <user>/controls.txt (missing = defaults)
    void SaveBindings();

    // Main thread: every SDL event (keyboard, mouse, text, window).
    void OnSDLEvent(const SDL_Event& event);

    // Adds the keyboard/mouse input for this moment to pad 0 (any thread, idempotent).
    void Apply(XAMINPUT_GAMEPAD& pad);

    // The game called XamInputGetKeystrokeEx (its menus read keystrokes, gameplay does not).
    void NoteKeystrokePoll();
    bool IsMenuMode();
    // A controller / scripted pad was used (button pictures switch back to the pad).
    void NoteControllerUsed();
    bool IsKeyboardMouseActive();

    // Render thread, once per frame (canvas = the 16:9 picture in window pixels): updates the glyph
    // mode and returns true if a cursor should be drawn by the overlay (script-driven mouse in
    // hidden test runs; a real mouse uses the SDL cursor).
    void SetCanvas(int x, int y, int w, int h);
    void UpdateGlyphs();
    bool GetOverlayCursor(float& x, float& y); // 1280x720 units

    // Overlays (text entry, achievement list): mouse in 1280x720 units, clicks/wheel since last call.
    struct MouseState { float x = -1, y = -1; int leftClicks = 0, rightClicks = 0; float wheel = 0; bool moved = false; };
    MouseState TakeOverlayMouse();
    // Typed text / editing keys for the text entry (UTF-8 text, or one of the special keys).
    enum class EditKey { None, Backspace, Enter, Escape, Left, Right, Delete, Home, End };
    struct TextEvent { std::string text; EditKey key = EditKey::None; };
    std::vector<TextEvent> TakeTextEvents();
    void SetTextCapture(bool on); // while on, the keyboard drives the text box only (not the pad)

    // Controls page: next key / mouse button press is returned by TakeCapturedCode (Esc = cancel -> -1).
    void BeginCapture();
    bool IsCapturing();
    bool TakeCapturedCode(int& code);

    // Test scripts (--input-script / --input-pipe). Positions in 1280x720 units.
    void ScriptKey(int scancode, bool down);
    void ScriptMouseMove(float x, float y);
    void ScriptMouseButton(int button, bool down); // MOUSE_LEFT / MOUSE_RIGHT / MOUSE_MIDDLE
    void ScriptWheel(float steps);
    void ScriptText(const std::string& utf8);
    // Step 12c: test runs can also push real SDL keyboard / mouse events (the same path a real mouse and
    // keyboard take: SDL event -> OnSDLEvent / settings menu), marked with this window id so the
    // "tests ignore physical input" rule lets them through. Positions in 1280x720 game units.
    constexpr uint32_t kInjectedWindowId = 0x7E57;
    void PushRealMouseMove(float x, float y);
    void PushRealMouseButton(int button, bool down, float x, float y);
    void PushRealKey(int scancode, bool down);
    void PushRealText(const std::string& utf8);
    void PushRealWheel(float steps);
    int ParseKeyName(const std::string& name); // "F", "Escape", "Left Shift", "1", "Space", "MouseLeft", ...

    // Step 10: mouse picking (hid/mouse_pick.cpp, guest main thread).
    struct PickInput
    {
        float x = -1, y = -1;   // 1280x720 units
        bool inside = false, leftHeld = false, standStill = false;
        uint32_t pressSerial = 0;     // + 1 for every gameplay left press
        uint32_t menuClickSerial = 0; // + 1 for every left click in a game menu
        uint32_t moveSerial = 0;      // + 1 for every mouse move
    };
    PickInput GetPickInput();
    void PickStick(bool on, float lsx, float lsy);  // left stick while a picked target is followed
    void PickPulse(uint16_t buttons, double delay, double duration, float lsx = 0, float lsy = 0, bool stick = false);

    // Glyph painter used by gpu/button_glyphs.cpp (key caps / mouse pictures).
    bool PaintGlyph(int kind, float* px, int canvasW, int canvasH, int x, int y, int w, int h);
}
