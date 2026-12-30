#pragma once

// Step 9b - on-screen text entry for XamShowKeyboardUI (hero name, pet name).
//
// A Torchlight-styled box with the prompt, the text and a QWERTY on-screen keyboard. Type with the
// physical keyboard (Enter = done, Esc = cancel), click the keys with the mouse, or use the controller:
// D-pad / left stick = move, Cross = type the key, Circle = backspace, Triangle = space,
// Square = shift, Options (Start) = done, Create (Back) = cancel. The game gets the text through the
// XOVERLAPPED like the real system keyboard (pending until Done / cancel).
struct ImDrawList;

namespace TextEntry
{
    // done(ok, text): ok = false when cancelled (the game keeps its old text). Returns false if a text
    // entry is already open.
    bool Begin(std::u16string title, std::u16string description, std::u16string defaultText, uint32_t maxLength,
        std::function<void(bool ok, const std::u16string& text)> done);
    bool IsOpen();

    // Render thread (inside the overlay ImGui frame): input + drawing. W/H canvas pixels, u = H / 720.
    void Draw(ImDrawList* dl, float W, float H, float u, double now);
}
