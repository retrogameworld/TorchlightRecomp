#pragma once

// Step 9a - sharp text at high render resolutions (our own code).
//
// Torchlight draws its UI text with CEGUI 0.6 FreeType fonts: every glyph is rendered by the game's own
// FreeType (recompiled guest code) at the 1280x720 size and packed into a 256x256 A8R8G8B8 "glyph page"
// that is uploaded with D3DXLoadSurfaceFromMemory. Upscaled to 1440p/4K that text is soft.
// FontScale keeps the game exactly as it is (same FreeType calls, same 1x atlas layout, same glyph
// metrics, so the text layout cannot change) and only builds a sharper host copy of each glyph page:
//  1. after every FT_Load_Glyph(..., FT_LOAD_RENDER) the hinted outline FreeType just rendered
//     (slot->outline, 26.6 pixels) and the 1x bitmap are recorded;
//  2. when a glyph page is uploaded, the recorded glyphs are located in it (CEGUI's packing order,
//     verified against the 1x pixels) and each outline is rasterized again at the render scale into a
//     page that is scale x larger; the host texture is created at that size. UVs stay the same.
// TL_NO_FONT_SCALE=1 disables it.

namespace FontScale
{
    bool Enabled();

    // Called after a successful guest FT_Load_Glyph. slot = face->glyph (guest address).
    void OnGlyphLoaded(uint8_t* base, uint32_t face, uint32_t glyphIndex, uint32_t loadFlags);

    // alphaAt(x, y) returns the alpha of the 1x page pixel. On success out holds outW x outH alpha
    // values (scale x the page) and the pending glyph list is consumed.
    bool BuildScaledPage(uint32_t width, uint32_t height, const std::function<uint8_t(uint32_t, uint32_t)>& alphaAt, float scale,
        std::vector<uint8_t>& outAlpha, uint32_t& outW, uint32_t& outH);

    // Number of glyphs rendered since the last page (0 = no page can be pending).
    size_t PendingGlyphs();
}
