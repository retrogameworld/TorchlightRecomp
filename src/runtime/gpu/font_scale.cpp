#include <stdafx.h>
#include "font_scale.h"
#include <os/logger.h>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include <stb_truetype.h>

// Step 9a - see font_scale.h.

namespace
{
    struct Glyph
    {
        int w = 0, h = 0, left = 0, top = 0;
        std::vector<uint8_t> pixels;      // 1x coverage, w*h
        std::vector<stbtt_vertex> verts;  // hinted outline in 26.6 pixels (empty: upscale the bitmap)
    };

    std::mutex g_mutex;
    std::vector<Glyph> g_pending;

    uint32_t U32(const uint8_t* base, uint32_t a) { return __builtin_bswap32(*reinterpret_cast<const uint32_t*>(base + a)); }
    int32_t S32(const uint8_t* base, uint32_t a) { return int32_t(U32(base, a)); }
    int16_t S16(const uint8_t* base, uint32_t a) { return int16_t(__builtin_bswap16(*reinterpret_cast<const uint16_t*>(base + a))); }

    // FT_Outline (guest, 26.6) -> stb_truetype vertex list (same decomposition rules as FT_Outline_Decompose).
    bool ConvertOutline(const uint8_t* base, uint32_t outline, std::vector<stbtt_vertex>& out)
    {
        const int nContours = S16(base, outline + 0);
        const int nPoints = S16(base, outline + 2);
        const uint32_t points = U32(base, outline + 4), tags = U32(base, outline + 8), contours = U32(base, outline + 12);
        if (nContours <= 0 || nPoints <= 0 || nPoints > 4000 || points == 0 || tags == 0 || contours == 0)
            return false;

        struct P { float x, y; int tag; };
        auto pt = [&](int i) { return P{ float(S32(base, points + i * 8)), float(S32(base, points + i * 8 + 4)), int(base[tags + i]) & 3 }; };
        auto add = [&](uint8_t type, float x, float y, float cx = 0, float cy = 0, float cx1 = 0, float cy1 = 0)
        {
            stbtt_vertex v{};
            v.type = type;
            v.x = stbtt_vertex_type(std::lround(x)); v.y = stbtt_vertex_type(std::lround(y));
            v.cx = stbtt_vertex_type(std::lround(cx)); v.cy = stbtt_vertex_type(std::lround(cy));
            v.cx1 = stbtt_vertex_type(std::lround(cx1)); v.cy1 = stbtt_vertex_type(std::lround(cy1));
            out.push_back(v);
        };

        int first = 0;
        for (int c = 0; c < nContours; c++)
        {
            const int last = S16(base, contours + c * 2);
            if (last < first || last >= nPoints)
                return false;
            const int n = last - first + 1;
            std::vector<P> ring(n);
            for (int i = 0; i < n; i++)
                ring[i] = pt(first + i);
            first = last + 1;
            if (n < 2)
                continue;

            // start on an on-curve point (or the middle of two conic controls)
            int startIdx = -1;
            for (int i = 0; i < n; i++)
                if (ring[i].tag == 1) { startIdx = i; break; }
            P start;
            if (startIdx >= 0)
            {
                std::rotate(ring.begin(), ring.begin() + startIdx, ring.end());
                start = ring[0];
            }
            else
            {
                start = P{ (ring[0].x + ring[1].x) * 0.5f, (ring[0].y + ring[1].y) * 0.5f, 1 };
                ring.insert(ring.begin() + 1, start);
                std::rotate(ring.begin(), ring.begin() + 1, ring.end());
            }
            add(STBTT_vmove, start.x, start.y);

            bool haveConic = false;
            P conic{};
            std::vector<P> cubic;
            const size_t count = ring.size();
            for (size_t k = 1; k <= count; k++)
            {
                const P p = (k == count) ? start : ring[k];
                if (p.tag == 1) // on curve
                {
                    if (cubic.size() == 2)
                        add(STBTT_vcubic, p.x, p.y, cubic[0].x, cubic[0].y, cubic[1].x, cubic[1].y);
                    else if (haveConic)
                        add(STBTT_vcurve, p.x, p.y, conic.x, conic.y);
                    else
                        add(STBTT_vline, p.x, p.y);
                    haveConic = false;
                    cubic.clear();
                }
                else if (p.tag == 0) // conic control
                {
                    if (haveConic)
                    {
                        const float mx = (conic.x + p.x) * 0.5f, my = (conic.y + p.y) * 0.5f;
                        add(STBTT_vcurve, mx, my, conic.x, conic.y);
                    }
                    conic = p;
                    haveConic = true;
                }
                else // cubic control
                {
                    cubic.push_back(p);
                    if (cubic.size() > 2)
                        return false;
                }
            }
        }
        return !out.empty();
    }
}

bool FontScale::Enabled()
{
    static const bool enabled = getenv("TL_NO_FONT_SCALE") == nullptr;
    return enabled;
}

size_t FontScale::PendingGlyphs()
{
    std::lock_guard lock(g_mutex);
    return g_pending.size();
}

void FontScale::OnGlyphLoaded(uint8_t* base, uint32_t face, uint32_t glyphIndex, uint32_t loadFlags)
{
    if (!Enabled() || (loadFlags & 4) == 0 || face == 0) // FT_LOAD_RENDER only
        return;
    const uint32_t slot = U32(base, face + 84);
    if (slot == 0 || U32(base, slot + 72) != 0x62697473) // FT_GLYPH_FORMAT_BITMAP 'bits'
        return;
    Glyph g;
    const uint32_t rows = U32(base, slot + 76), width = U32(base, slot + 80);
    const int32_t pitch = S32(base, slot + 84);
    const uint32_t buffer = U32(base, slot + 88);
    const uint8_t mode = base[slot + 94];
    g.w = int(width);
    g.h = int(rows);
    g.left = S32(base, slot + 100);
    g.top = S32(base, slot + 104);
    if (mode != 2 || g.w > 512 || g.h > 512) // FT_PIXEL_MODE_GRAY
        return;
    g.pixels.resize(size_t(g.w) * g.h);
    if (buffer)
        for (int y = 0; y < g.h; y++)
            for (int x = 0; x < g.w; x++)
                g.pixels[size_t(y) * g.w + x] = base[buffer + uint32_t(int64_t(y) * pitch + x)];
    if (!ConvertOutline(base, slot + 108, g.verts))
        g.verts.clear();

    std::lock_guard lock(g_mutex);
    if (g_pending.size() > 4096)
        g_pending.clear();
    g_pending.push_back(std::move(g));
}

bool FontScale::BuildScaledPage(uint32_t width, uint32_t height, const std::function<uint8_t(uint32_t, uint32_t)>& alphaAt, float scale,
    std::vector<uint8_t>& outAlpha, uint32_t& outW, uint32_t& outH)
{
    std::vector<Glyph> glyphs;
    {
        std::lock_guard lock(g_mutex);
        glyphs.swap(g_pending);
    }
    if (!Enabled() || glyphs.empty() || width != height || width < 16 || scale <= 1.01f)
        return false;

    // CEGUI 0.6 FreeTypeFont::rasterize packing: left to right, rows as high as their tallest glyph,
    // INTER_GLYPH_PAD_SPACE (2) around every glyph. Positions are verified against the 1x pixels.
    struct Placed { int x, y; bool ok; };
    auto pack = [&](int pad, std::vector<Placed>& placed) -> int
    {
        placed.assign(glyphs.size(), Placed{ 0, 0, false });
        int x = pad, y = pad, yb = pad, verified = 0;
        const int size = int(width);
        for (size_t i = 0; i < glyphs.size(); i++)
        {
            const Glyph& g = glyphs[i];
            const int gw = g.w + pad, gh = g.h + pad;
            if (x + gw > size) { x = pad; y = yb; }
            if (y + gh > size)
                break;
            bool ok = g.w > 0 && g.h > 0;
            for (int yy = 0; ok && yy < g.h; yy++)
                for (int xx = 0; xx < g.w; xx++)
                    if (alphaAt(uint32_t(x + xx), uint32_t(y + yy)) != g.pixels[size_t(yy) * g.w + xx]) { ok = false; break; }
            placed[i] = Placed{ x, y, ok };
            if (ok) verified++;
            x += gw;
            yb = std::max(yb, y + gh);
        }
        return verified;
    };

    std::vector<Placed> placed, best;
    int bestVerified = -1, bestPad = 0;
    for (int pad : { 2, 1, 3, 0, 4 })
    {
        const int v = pack(pad, placed);
        if (v > bestVerified) { bestVerified = v; best = placed; bestPad = pad; }
        if (v == int(glyphs.size()))
            break;
    }
    size_t nonEmpty = 0;
    for (auto& g : glyphs)
        if (g.w > 0 && g.h > 0) nonEmpty++;
    if (nonEmpty == 0 || bestVerified < int(nonEmpty * 8 / 10))
    {
        static std::atomic<int> s_fail;
        if (s_fail.fetch_add(1) < 10)
            LOGFN("[font] {}x{} page: only {} of {} glyphs found at their packed positions; keeping the 1x page", width, height, bestVerified, nonEmpty);
        return false;
    }

    outW = std::max(1u, uint32_t(std::ceil(float(width) * scale - 0.01f)));   // same as video.cpp ScaleDim
    outH = std::max(1u, uint32_t(std::ceil(float(height) * scale - 0.01f)));
    outAlpha.assign(size_t(outW) * outH, 0);

    // Start from a bilinear upscale of the whole 1x page (keeps anything that is not a recorded glyph).
    for (uint32_t v = 0; v < outH; v++)
    {
        const float fy = (float(v) + 0.5f) / scale - 0.5f;
        const int y0 = std::clamp(int(std::floor(fy)), 0, int(height) - 1), y1 = std::min(y0 + 1, int(height) - 1);
        const float ty = std::clamp(fy - float(y0), 0.0f, 1.0f);
        for (uint32_t u = 0; u < outW; u++)
        {
            const float fx = (float(u) + 0.5f) / scale - 0.5f;
            const int x0 = std::clamp(int(std::floor(fx)), 0, int(width) - 1), x1 = std::min(x0 + 1, int(width) - 1);
            const float tx = std::clamp(fx - float(x0), 0.0f, 1.0f);
            const float a = (alphaAt(x0, y0) * (1 - tx) + alphaAt(x1, y0) * tx) * (1 - ty) + (alphaAt(x0, y1) * (1 - tx) + alphaAt(x1, y1) * tx) * ty;
            outAlpha[size_t(v) * outW + u] = uint8_t(std::lround(a));
        }
    }

    // Sharp glyphs: the hinted outline FreeType rendered at 1x, rasterized again at the render scale
    // into exactly the area the 1x bitmap covers.
    int sharp = 0;
    std::vector<uint8_t> tmp;
    for (size_t i = 0; i < glyphs.size(); i++)
    {
        const Glyph& g = glyphs[i];
        const Placed& p = best[i];
        if (!p.ok || g.verts.empty())
            continue;
        const int gx0 = int(std::floor(float(p.x) * scale)), gy0 = int(std::floor(float(p.y) * scale));
        const int gx1 = std::min(int(outW), int(std::ceil(float(p.x + g.w) * scale)));
        const int gy1 = std::min(int(outH), int(std::ceil(float(p.y + g.h) * scale)));
        const int tw = gx1 - gx0, th = gy1 - gy0;
        if (tw <= 0 || th <= 0)
            continue;
        tmp.assign(size_t(tw) * th, 0);
        stbtt__bitmap bmp{ tw, th, tw, tmp.data() };
        const float s = scale / 64.0f;
        const float shiftX = float(p.x - g.left) * scale - float(gx0);
        const float shiftY = float(p.y + g.top) * scale - float(gy0);
        stbtt_Rasterize(&bmp, 0.35f, const_cast<stbtt_vertex*>(g.verts.data()), int(g.verts.size()), s, s, shiftX, shiftY, 0, 0, 1, nullptr);
        for (int y = 0; y < th; y++)
            memcpy(&outAlpha[size_t(gy0 + y) * outW + gx0], &tmp[size_t(y) * tw], size_t(tw));
        sharp++;
    }

    static std::atomic<int> s_logged;
    if (s_logged.fetch_add(1) < 20)
        LOGFN("[font] glyph page {}x{} -> {}x{} (scale {:.2f}): {} glyphs, {} found (pad {}), {} re-rasterized sharp", width, height, outW, outH,
            scale, glyphs.size(), bestVerified, bestPad, sharp);
    return true;
}
