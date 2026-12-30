#pragma once

// Step 9b: shared look of our overlays (PC settings menu, name entry, achievements). Implemented in
// settings_menu.cpp, which owns the ImGui context, the fonts (the game's own BRLNSDB.TTF / Torchlight
// Regular.ttf read from pak.zip at runtime) and the font atlas (achievement icons are packed into it).
#include <imgui.h>

namespace UiStyle
{
    inline const ImU32 Gold = IM_COL32(214, 168, 86, 255);
    inline const ImU32 GoldDark = IM_COL32(120, 88, 44, 255);
    inline const ImU32 Title = IM_COL32(246, 196, 92, 255);
    inline const ImU32 Text = IM_COL32(240, 228, 200, 255);
    inline const ImU32 TextDim = IM_COL32(128, 116, 96, 255);
    inline const ImU32 Value = IM_COL32(255, 222, 140, 255);
    inline const ImU32 Help = IM_COL32(214, 200, 166, 255);
    inline const ImU32 Status = IM_COL32(255, 160, 80, 255);

    ImFont* Body();   // 25 px at 720p
    ImFont* Small();  // 19 px
    ImFont* Large();  // 46 px (title font)

    void TextShadow(ImDrawList* dl, ImFont* font, float size, ImVec2 pos, ImU32 col, const char* text, float u, float wrap = 0.0f);
    void Gem(ImDrawList* dl, ImVec2 c, float r, ImU32 col);
    // Dark brown panel with the gold double frame and corner gems.
    void Panel(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float u, float alpha = 1.0f);
    // Red / orange highlight bar like the game's selected buttons.
    void Highlight(ImDrawList* dl, ImVec2 p0, ImVec2 p1, float u);
    // Pad (PlayStation / Xbox) or keyboard glyph for a hint: button 0 Cross/A, 1 Circle/B, 2 Square/X,
    // 3 Triangle/Y, 4 Options/Start. Returns its width.
    float PadGlyph(ImDrawList* dl, ImVec2 c, float r, int button, float u);
    float KeyCap(ImDrawList* dl, ImVec2 pos, float h, const char* text, float u);
    // A hint "glyph + label" drawn right-aligned ending at x (x moves left). Keyboard text replaces the
    // pad glyph while the keyboard / mouse was used last.
    void Hint(ImDrawList* dl, float& x, float y, int button, const char* keyText, const char* label, float u);

    // Achievement icon in the font atlas (index 0..63), gray = locked look. False if not loaded.
    bool IconUV(int index, bool gray, ImVec2& uv0, ImVec2& uv1);
    ImTextureID AtlasTexture();
}
