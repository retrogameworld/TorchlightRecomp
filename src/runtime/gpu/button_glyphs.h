#pragma once

// Step 7: PlayStation button prompts. The game's controller glyphs live in four shared 1024x1024
// DXT3 UI atlases in pak.zip (media/UI/icons2/widgets.dds, widgets1.dds, widgets2.dds, ratings.dds;
// rectangles from the matching CEGUI .imageset files). When button_style = "playstation", the
// D3DX texture loader hands every DDS to Patch(): the four atlases are recognised by size + FNV-1a
// hash, decoded to RGBA and the Xbox glyph rectangles are repainted with our own procedurally drawn
// PlayStation icons (cross / circle / square / triangle, L1/R1/L2/R2, Options/Create, PS button on the
// help-screen controller picture). UVs stay the same; the texture becomes uncompressed BGRA8.
namespace ButtonGlyphs
{
    // Returns true and fills bgra (width*height*4 bytes, B8G8R8A8) if dds is one of the glyph atlases.
    // pcInterface: also remove the Xbox LIVE Arcade logo (startup splash) from ratings.dds.
    // decodeAlways (Step 8): also decode an atlas that needs no change, so the icons can be switched at runtime.
    // Step 22: hiresRgba / hiresSize = an AI-upscaled copy of the atlas (square RGBA, 1024 * S) to start from.
    bool Patch(const uint8_t* dds, uint32_t size, bool playstation, bool pcInterface, std::vector<uint8_t>& bgra, uint32_t& width, uint32_t& height,
        bool decodeAlways = false, const uint8_t* hiresRgba = nullptr, uint32_t hiresSize = 0);

    // Debug/test: draws every icon onto a sheet (for screenshots of the icon set).
    void DrawTestSheet(std::vector<uint8_t>& bgra, uint32_t& width, uint32_t& height);

    // Step 9b: keyboard / mouse button pictures. While a painter is set and returns true for a glyph
    // kind (0 Cross, 1 Circle, 2 Square, 3 Triangle, 4 L1, 5 R1, 6 L2, 7 R2, 8 Options, 9 Create), it
    // paints that rectangle instead of the PlayStation / Xbox picture (px = straight-alpha RGBA floats).
    // Decoded atlases are cached, so a repaint (Video::ReloadButtonGlyphs) is cheap.
    using KeyPainter = bool (*)(int kind, float* px, int canvasW, int canvasH, int x, int y, int w, int h);
    void SetKeyPainter(KeyPainter painter);
}
