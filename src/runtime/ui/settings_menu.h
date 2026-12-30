#pragma once

// Step 8 - in-game PC settings menu (Dear ImGui draw lists, drawn by gpu/video.cpp on top of the
// presented frame). Opened from the game's Options -> "PC Settings" (the old "Set Storage Device"
// button: the game calls XamShowDeviceSelectorUI for it), or anywhere with F1 / the PS (Guide)
// button. Works with a controller (D-pad / left stick, Cross = change, Circle = back), the keyboard
// (arrows, Enter, Esc) and the mouse (click the arrows or a value, mouse wheel, right click = back).
// Every change is applied at once where possible and saved to TorchlightRecomp.toml.

struct ImDrawData;
union SDL_Event;

namespace SettingsMenu
{
    // fromGame: opened by the game's Options menu; onClose runs when the menu closes.
    void Open(bool fromGame, std::function<void()> onClose = {});
    void Close();
    void Toggle();               // F1 (main thread) - thread safe
    void OpenAtStart();          // --settings-menu: open as soon as the first frame is shown
    bool IsOpen();

    // Called by hid::GetState: the game sees a neutral pad while the menu is open and until every
    // button is released after it closed.
    void FilterGamePad(XAMINPUT_GAMEPAD& pad);
    // Step 9b: after an overlay closes, the game sees a neutral pad until every button is released.
    void BlockUntilRelease();

    // Main thread: mouse events (window pixels).
    void OnSDLEvent(const SDL_Event& event);
    // Test scripts: mouse position in 1280x720 menu coordinates, optional click / wheel steps.
    void ScriptMouse(float x, float y, bool click, float wheel);

    // Render thread (video lock held), once per presented frame. The canvas is the 16:9 picture area
    // of the window in swap-chain pixels. Returns the menu's draw data, or null when it is closed.
    ImDrawData* Update(int canvasX, int canvasY, int canvasW, int canvasH);

    // Step 40: "Please plug in a controller to play" (Continue / Quit) while every controller is unplugged;
    // the game is paused (gpu/video.cpp keeps presenting the last frame) until Continue with a controller.
    bool PadPromptActive();
    // Main thread: keyboard for the prompt (arrows / Tab, Enter / Space, Esc).
    void OnPadPromptEvent(const SDL_Event& event);
}
