// Step 7: PlayStation button glyphs, drawn procedurally (our own art). See button_glyphs.h.
#include <stdafx.h>
#include "button_glyphs.h"
#include <os/logger.h>

namespace
{
    struct Color { float r, g, b, a; };

    // Straight-alpha RGBA float canvas with analytic anti-aliasing (coverage from signed distance).
    struct Canvas
    {
        int w = 0, h = 0;
        std::vector<float> px; // r g b a
        float s = 1.0f;        // Step 22: pixels per drawing unit (all drawing code uses 1024-atlas units)

        Canvas(int width, int height) : w(width), h(height), px(size_t(width) * height * 4, 0.0f) {}

        void Blend(int x, int y, Color c, float coverage)
        {
            if (x < 0 || y < 0 || x >= w || y >= h || coverage <= 0.0f)
                return;
            float* d = &px[(size_t(y) * w + x) * 4];
            const float sa = std::clamp(c.a * coverage, 0.0f, 1.0f);
            const float da = d[3];
            const float oa = sa + da * (1.0f - sa);
            if (oa <= 0.0f)
                return;
            d[0] = (c.r * sa + d[0] * da * (1.0f - sa)) / oa;
            d[1] = (c.g * sa + d[1] * da * (1.0f - sa)) / oa;
            d[2] = (c.b * sa + d[2] * da * (1.0f - sa)) / oa;
            d[3] = oa;
        }

        void Clear(int x0, int y0, int x1, int y1)
        {
            x0 = int(x0 * s); y0 = int(y0 * s); x1 = int(x1 * s); y1 = int(y1 * s);
            for (int y = std::max(0, y0); y < std::min(h, y1); y++)
                for (int x = std::max(0, x0); x < std::min(w, x1); x++)
                    std::fill_n(&px[(size_t(y) * w + x) * 4], 4, 0.0f);
        }

        // sdf(x, y) in pixels (negative inside), colour(x, y).
        template<typename Sdf, typename Col>
        void Fill(float x0, float y0, float x1, float y1, Sdf sdf, Col colour)
        {
            for (int y = int(std::floor(y0 * s)); y < int(std::ceil(y1 * s)); y++)
                for (int x = int(std::floor(x0 * s)); x < int(std::ceil(x1 * s)); x++)
                {
                    const float fx = (x + 0.5f) / s, fy = (y + 0.5f) / s;
                    const float cov = std::clamp(0.5f - sdf(fx, fy) * s, 0.0f, 1.0f);
                    if (cov > 0.0f)
                        Blend(x, y, colour(fx, fy), cov);
                }
        }
    };

    Color Rgb(int r, int g, int b, float a = 1.0f) { return { r / 255.0f, g / 255.0f, b / 255.0f, a }; }
    Color Mix(Color a, Color b, float t) { t = std::clamp(t, 0.0f, 1.0f); return { a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t }; }

    float Length(float x, float y) { return std::sqrt(x * x + y * y); }

    float SdCircle(float x, float y, float cx, float cy, float r) { return Length(x - cx, y - cy) - r; }

    float SdRoundRect(float x, float y, float cx, float cy, float hw, float hh, float rad)
    {
        rad = std::min({ rad, hw, hh });
        const float qx = std::abs(x - cx) - (hw - rad), qy = std::abs(y - cy) - (hh - rad);
        return Length(std::max(qx, 0.0f), std::max(qy, 0.0f)) + std::min(std::max(qx, qy), 0.0f) - rad;
    }

    float SdSegment(float x, float y, float ax, float ay, float bx, float by)
    {
        const float px = x - ax, py = y - ay, dx = bx - ax, dy = by - ay;
        const float len2 = dx * dx + dy * dy;
        const float t = len2 > 0 ? std::clamp((px * dx + py * dy) / len2, 0.0f, 1.0f) : 0.0f;
        return Length(px - dx * t, py - dy * t);
    }

    struct Seg { float ax, ay, bx, by; };

    // Strokes (round caps) given in pixels.
    void Strokes(Canvas& c, const std::vector<Seg>& segs, float width, Color col)
    {
        if (segs.empty())
            return;
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (auto& s : segs)
        {
            x0 = std::min({ x0, s.ax, s.bx }); y0 = std::min({ y0, s.ay, s.by });
            x1 = std::max({ x1, s.ax, s.bx }); y1 = std::max({ y1, s.ay, s.by });
        }
        const float m = width + 1.0f;
        c.Fill(x0 - m, y0 - m, x1 + m, y1 + m, [&](float x, float y)
        {
            float d = 1e9f;
            for (auto& s : segs) d = std::min(d, SdSegment(x, y, s.ax, s.ay, s.bx, s.by));
            return d - width * 0.5f;
        }, [&](float, float) { return col; });
    }

    // Tiny stroke font (4 x 7 units per character) for the shoulder/trigger labels.
    const std::vector<Seg>& Glyph(char ch)
    {
        static const std::unordered_map<char, std::vector<Seg>> font =
        {
            { 'L', { { 0, 0, 0, 7 }, { 0, 7, 4, 7 } } },
            { 'R', { { 0, 7, 0, 0 }, { 0, 0, 2.8f, 0 }, { 2.8f, 0, 4, 1.1f }, { 4, 1.1f, 4, 2.6f }, { 4, 2.6f, 2.8f, 3.7f }, { 2.8f, 3.7f, 0, 3.7f }, { 2.0f, 3.7f, 4, 7 } } },
            { '1', { { 0.8f, 1.4f, 2.4f, 0 }, { 2.4f, 0, 2.4f, 7 } } },
            { '2', { { 0.2f, 1.2f, 1.2f, 0 }, { 1.2f, 0, 2.9f, 0 }, { 2.9f, 0, 4, 1.2f }, { 4, 1.2f, 4, 2.4f }, { 4, 2.4f, 0, 7 }, { 0, 7, 4.2f, 7 } } },
            { '3', { { 0.2f, 0.6f, 1.2f, 0 }, { 1.2f, 0, 3.0f, 0 }, { 3.0f, 0, 4, 1.0f }, { 4, 1.0f, 4, 2.4f }, { 4, 2.4f, 3.0f, 3.4f }, { 3.0f, 3.4f, 1.5f, 3.4f },
                     { 3.0f, 3.4f, 4, 4.4f }, { 4, 4.4f, 4, 6.0f }, { 4, 6.0f, 3.0f, 7 }, { 3.0f, 7, 1.2f, 7 }, { 1.2f, 7, 0.2f, 6.4f } } },
        };
        static const std::vector<Seg> none;
        auto it = font.find(ch);
        return it != font.end() ? it->second : none;
    }

    void Text(Canvas& c, const char* text, float cx, float cy, float height, float stroke, Color col)
    {
        const float s = height / 7.0f;
        const size_t n = strlen(text);
        const float advance = 5.6f * s;
        const float total = n * advance - 1.6f * s;
        float x = cx - total * 0.5f;
        const float y = cy - height * 0.5f;
        std::vector<Seg> segs;
        for (size_t i = 0; i < n; i++, x += advance)
            for (auto& g : Glyph(text[i]))
                segs.push_back({ x + g.ax * s, y + g.ay * s, x + g.bx * s, y + g.by * s });
        Strokes(c, segs, stroke, col);
    }

    // Dark DualSense-style button cap with a light rim and a soft top highlight.
    void ButtonCap(Canvas& c, float x0, float y0, float x1, float y1, float radius)
    {
        const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, hw = (x1 - x0) * 0.5f, hh = (y1 - y0) * 0.5f;
        c.Fill(x0, y0, x1, y1, [&](float x, float y) { return SdRoundRect(x, y, cx, cy, hw, hh, radius); },
            [&](float, float y) { return Mix(Rgb(190, 192, 198), Rgb(105, 107, 114), (y - y0) / (y1 - y0)); });
        c.Fill(x0, y0, x1, y1, [&](float x, float y) { return SdRoundRect(x, y, cx, cy, hw - 1.3f, hh - 1.3f, radius - 1.3f); },
            [&](float, float y) { return Mix(Rgb(70, 72, 80), Rgb(20, 21, 25), (y - y0) / (y1 - y0)); });
    }

    enum class Face { Cross, Circle, Square, Triangle };

    void FaceButton(Canvas& c, float x, float y, float w, float h, Face face, bool cap = true)
    {
        const float cx = x + w * 0.5f, cy = y + h * 0.5f, r = std::min(w, h) * 0.5f - 0.5f;
        if (cap)
            ButtonCap(c, cx - r, cy - r, cx + r, cy + r, r);
        const float s = r * 0.48f, stroke = std::max(1.6f, r * 0.2f);
        switch (face)
        {
        case Face::Cross:
            Strokes(c, { { cx - s, cy - s, cx + s, cy + s }, { cx - s, cy + s, cx + s, cy - s } }, stroke, Rgb(126, 182, 238));
            break;
        case Face::Circle:
            c.Fill(cx - r, cy - r, cx + r, cy + r, [&](float px, float py) { return std::abs(SdCircle(px, py, cx, cy, s * 1.05f)) - stroke * 0.5f; },
                [](float, float) { return Rgb(255, 104, 104); });
            break;
        case Face::Square:
            c.Fill(cx - r, cy - r, cx + r, cy + r, [&](float px, float py) { return std::abs(SdRoundRect(px, py, cx, cy, s * 0.92f, s * 0.92f, 0.6f)) - stroke * 0.5f; },
                [](float, float) { return Rgb(232, 150, 216); });
            break;
        case Face::Triangle:
        {
            const float tr = s * 1.18f, ty = cy + s * 0.12f;
            const float ax = cx, ay = ty - tr, bx = cx + tr * 0.866f, by = ty + tr * 0.5f, qx = cx - tr * 0.866f, qy = ty + tr * 0.5f;
            Strokes(c, { { ax, ay, bx, by }, { bx, by, qx, qy }, { qx, qy, ax, ay } }, stroke, Rgb(70, 226, 178));
            break;
        }
        }
    }

    void Shoulder(Canvas& c, float x, float y, float w, float h, const char* label)
    {
        ButtonCap(c, x + 0.5f, y + 0.5f, x + w - 0.5f, y + h - 0.5f, h * 0.32f);
        Text(c, label, x + w * 0.5f, y + h * 0.5f, h * 0.5f, std::max(1.6f, h * 0.1f), Rgb(240, 240, 244));
    }

    void Trigger(Canvas& c, float x, float y, float w, float h, const char* label)
    {
        const float x0 = x + 0.5f, y0 = y + 0.5f, x1 = x + w - 0.5f, y1 = y + h - 0.5f;
        const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, hw = (x1 - x0) * 0.5f, hh = (y1 - y0) * 0.5f;
        // Trigger: rounded top, narrower curved bottom.
        auto sdf = [&](float px, float py, float inset)
        {
            const float t = std::clamp((py - y0) / (y1 - y0), 0.0f, 1.0f);
            const float halfW = hw * (1.0f - 0.18f * t * t) - inset;
            return SdRoundRect(px, py, cx, cy, halfW, hh - inset, w * 0.38f - inset);
        };
        c.Fill(x0, y0, x1, y1, [&](float px, float py) { return sdf(px, py, 0.0f); },
            [&](float, float py) { return Mix(Rgb(190, 192, 198), Rgb(105, 107, 114), (py - y0) / (y1 - y0)); });
        c.Fill(x0, y0, x1, y1, [&](float px, float py) { return sdf(px, py, 1.3f); },
            [&](float, float py) { return Mix(Rgb(70, 72, 80), Rgb(20, 21, 25), (py - y0) / (y1 - y0)); });
        Text(c, label, cx, y0 + h * 0.36f, w * 0.42f, std::max(1.5f, w * 0.075f), Rgb(240, 240, 244));
    }

    // Options (three lines) and Create (share arrow) buttons: small dark pills.
    void Pill(Canvas& c, float x, float y, float w, float h, bool options)
    {
        const float cx = x + w * 0.5f, cy = y + h * 0.5f;
        const float ph = h * 0.62f, pw = w * 0.86f;
        ButtonCap(c, cx - pw * 0.5f, cy - ph * 0.5f, cx + pw * 0.5f, cy + ph * 0.5f, ph * 0.5f);
        const Color white = Rgb(236, 236, 240);
        const float stroke = std::max(1.2f, h * 0.075f);
        if (options)
        {
            const float lw = pw * 0.22f, gap = ph * 0.2f;
            Strokes(c, { { cx - lw, cy - gap, cx + lw, cy - gap }, { cx - lw, cy, cx + lw, cy }, { cx - lw, cy + gap, cx + lw, cy + gap } }, stroke, white);
        }
        else
        {
            const float a = ph * 0.26f;
            Strokes(c, { { cx, cy + a * 0.6f, cx, cy - a }, { cx - a * 0.6f, cy - a * 0.4f, cx, cy - a }, { cx + a * 0.6f, cy - a * 0.4f, cx, cy - a },
                { cx - a * 1.1f, cy, cx - a * 1.1f, cy + a }, { cx - a * 1.1f, cy + a, cx + a * 1.1f, cy + a }, { cx + a * 1.1f, cy + a, cx + a * 1.1f, cy } }, stroke, white);
        }
    }

    // ---------------------------------------------------------------------------------------
    // DXT3 decode (PC little-endian DDS)
    void DecodeDxt3(const uint8_t* src, int w, int h, Canvas& out)
    {
        for (int by = 0; by < h / 4; by++)
            for (int bx = 0; bx < w / 4; bx++)
            {
                const uint8_t* b = src + (size_t(by) * (w / 4) + bx) * 16;
                const uint16_t c0 = uint16_t(b[8] | (b[9] << 8)), c1 = uint16_t(b[10] | (b[11] << 8));
                const uint32_t idx = uint32_t(b[12] | (b[13] << 8) | (b[14] << 16) | (uint32_t(b[15]) << 24));
                auto rgb = [](uint16_t c) { return std::array<float, 3>{ ((c >> 11) & 31) / 31.0f, ((c >> 5) & 63) / 63.0f, (c & 31) / 31.0f }; };
                const auto a0 = rgb(c0), a1 = rgb(c1);
                std::array<float, 3> pal[4] = { a0, a1, {}, {} };
                for (int k = 0; k < 3; k++)
                {
                    pal[2][k] = (2 * a0[k] + a1[k]) / 3.0f;
                    pal[3][k] = (a0[k] + 2 * a1[k]) / 3.0f;
                }
                for (int py = 0; py < 4; py++)
                    for (int px = 0; px < 4; px++)
                    {
                        const int i = py * 4 + px;
                        const float alpha = ((b[i / 2] >> ((i & 1) * 4)) & 15) / 15.0f;
                        const auto& c = pal[(idx >> (i * 2)) & 3];
                        float* d = &out.px[(size_t(by * 4 + py) * w + bx * 4 + px) * 4];
                        d[0] = c[0]; d[1] = c[1]; d[2] = c[2]; d[3] = alpha;
                    }
            }
    }

    uint64_t Fnv1a64(const uint8_t* data, size_t size)
    {
        uint64_t h = 0xCBF29CE484222325ull;
        for (size_t i = 0; i < size; i++)
            h = (h ^ data[i]) * 0x100000001B3ull;
        return h;
    }

    // Step 22: runs fn(begin, end) over [0, n) on several threads (4096x4096 atlases)
    template<typename Fn>
    void ParallelRange(size_t n, Fn fn)
    {
        const size_t parts = n >= (1u << 20) ? std::clamp<size_t>(std::thread::hardware_concurrency(), 1, 8) : 1;
        std::vector<std::thread> threads;
        for (size_t p = 1; p < parts; p++)
            threads.emplace_back([&, p] { fn(n * p / parts, n * (p + 1) / parts); });
        fn(0, n / parts);
        for (auto& t : threads) t.join();
    }

    void ToBgra(const Canvas& c, std::vector<uint8_t>& out)
    {
        out.resize(size_t(c.w) * c.h * 4);
        ParallelRange(size_t(c.w) * c.h, [&](size_t b, size_t e) {
        for (size_t i = b; i < e; i++)
        {
            const float* s = &c.px[i * 4];
            out[i * 4 + 0] = uint8_t(std::lround(std::clamp(s[2], 0.0f, 1.0f) * 255.0f));
            out[i * 4 + 1] = uint8_t(std::lround(std::clamp(s[1], 0.0f, 1.0f) * 255.0f));
            out[i * 4 + 2] = uint8_t(std::lround(std::clamp(s[0], 0.0f, 1.0f) * 255.0f));
            out[i * 4 + 3] = uint8_t(std::lround(std::clamp(s[3], 0.0f, 1.0f) * 255.0f));
        }
        });
    }

    // Glyph rectangles (from the game's widgets*.imageset / ratings.imageset).
    enum class Kind { Cross, Circle, Square, Triangle, L1, R1, L2, R2, Options, Create };
    struct Rect { int x, y, w, h; Kind kind; };

    ButtonGlyphs::KeyPainter g_keyPainter = nullptr; // Step 9b

    void DrawKind(Canvas& c, const Rect& r, bool playstation = true)
    {
        if (g_keyPainter && c.s == 1.0f && g_keyPainter(int(r.kind), c.px.data(), c.w, c.h, r.x, r.y, r.w, r.h))
            return;
        if (!playstation)
            return; // keep the game's Xbox picture
        c.Clear(r.x, r.y, r.x + r.w, r.y + r.h);
        const float x = float(r.x), y = float(r.y), w = float(r.w), h = float(r.h);
        switch (r.kind)
        {
        case Kind::Cross: FaceButton(c, x, y, w, h, Face::Cross); break;
        case Kind::Circle: FaceButton(c, x, y, w, h, Face::Circle); break;
        case Kind::Square: FaceButton(c, x, y, w, h, Face::Square); break;
        case Kind::Triangle: FaceButton(c, x, y, w, h, Face::Triangle); break;
        case Kind::L1: Shoulder(c, x, y, w, h, "L1"); break;
        case Kind::R1: Shoulder(c, x, y, w, h, "R1"); break;
        case Kind::L2: Trigger(c, x, y, w, h, "L2"); break;
        case Kind::R2: Trigger(c, x, y, w, h, "R2"); break;
        case Kind::Options: Pill(c, x, y, w, h, true); break;
        case Kind::Create: Pill(c, x, y, w, h, false); break;
        }
    }

    // The Xbox 360 controller picture on the Help screen (ratings.dds "controller", 350x253 at 640,365):
    // the coloured A/B/X/Y become PlayStation face buttons, the Guide button a PS button and
    // Back/Start become Create/Options, at the same spots (the help labels point at them).
    void PatchControllerPicture(Canvas& c)
    {
        const float ox = 640, oy = 365;
        auto at = [&](int x, int y) { const float* p = &c.px[(size_t(oy + y) * c.w + size_t(ox + x)) * 4]; return Color{ p[0], p[1], p[2], 1.0f }; };
        const Color body = at(175, 104);   // controller shell colour just below the Guide button
        const Color body2 = at(175, 30);
        auto cover = [&](float cx, float cy, float r)
        {
            c.Fill(ox + cx - r - 1, oy + cy - r - 1, ox + cx + r + 1, oy + cy + r + 1, [&](float x, float y) { return SdCircle(x, y, ox + cx, oy + cy, r); },
                [&](float, float y) { return Mix(body2, body, (y - (oy + cy - r)) / (2 * r)); });
        };
        // Guide ring + the 1-4 player marks around it, and the BACK / START labels.
        cover(175.5f, 62.5f, 25.0f);
        c.Fill(ox + 120, oy + 46, ox + 232, oy + 76, [&](float x, float y) { return std::min(SdRoundRect(x, y, ox + 141, oy + 60, 16, 14, 8), SdRoundRect(x, y, ox + 211, oy + 60, 16, 14, 8)); },
            [&](float, float) { return Mix(body2, body, 0.5f); });
        // PS button: dark round cap.
        ButtonCap(c, ox + 175.5f - 9, oy + 62.5f - 9, ox + 175.5f + 9, oy + 62.5f + 9, 9);
        c.Fill(ox + 165, oy + 52, ox + 186, oy + 73, [&](float x, float y) { return std::abs(SdCircle(x, y, ox + 175.5f, oy + 62.5f, 4.5f)) - 0.8f; },
            [](float, float) { return Rgb(220, 222, 230, 0.9f); });
        Pill(c, ox + 141 - 12, oy + 63 - 8, 24, 16, false); // Create (was Back)
        Pill(c, ox + 211 - 12, oy + 63 - 8, 24, 16, true);  // Options (was Start)

        struct { float cx, cy, r; Face f; } faces[] =
        {
            { 268.5f, 37.5f, 11.5f, Face::Triangle }, // Y
            { 244.5f, 61.0f, 11.0f, Face::Square },   // X
            { 293.5f, 62.5f, 11.0f, Face::Circle },   // B
            { 269.0f, 85.5f, 11.0f, Face::Cross },    // A
        };
        for (auto& f : faces)
        {
            cover(f.cx, f.cy, f.r + 2.0f);
            FaceButton(c, ox + f.cx - f.r, oy + f.cy - f.r, f.r * 2, f.r * 2, f.f);
        }
    }

    // Step 21: the loading screen hourglass (ratings "hourglass", 32x32 at 978,72) drawn by us at the host
    // atlas' 4x size (the author: "the hourglass icon is very bad"). Brass caps and posts, glass bulbs, sand.
    void DrawHourglass(Canvas& c, int ox, int oy, int size)
    {
        c.Clear(ox, oy, ox + size, oy + size);
        const float k = size / 128.0f;
        auto X = [&](float x) { return ox + x * k; };
        auto Y = [&](float y) { return oy + y * k; };
        const float cx = 64;
        // glass outline: half width at height y (two bulbs, narrow neck at y = 64)
        auto halfW = [](float y)
        {
            const float t = std::abs(y - 64.0f) / 42.0f; // 0 at the neck, 1 at the caps
            return 4.0f + 30.0f * std::pow(std::clamp(t, 0.0f, 1.0f), 0.75f);
        };
        auto glass = [&](float px, float py, float inset)
        {
            const float y = (py - oy) / k, x = (px - ox) / k;
            if (y < 22 || y > 106) return 1e3f;
            return (std::abs(x - cx) - (halfW(y) - inset)) * k;
        };
        // glass body (light, see-through) with a bright rim
        c.Fill(X(20), Y(20), X(108), Y(108), [&](float px, float py) { return glass(px, py, 0); }, [](float, float) { return Rgb(210, 226, 240, 0.85f); });
        c.Fill(X(20), Y(20), X(108), Y(108), [&](float px, float py) { return glass(px, py, 2.2f); }, [](float, float) { return Rgb(60, 72, 92, 0.55f); });
        // sand: what is left in the top bulb (just above the neck) and the pile below, plus the stream
        auto sandTop = [&](float px, float py) { const float y = (py - oy) / k; return y < 44 || y > 62 ? 1e3f : glass(px, py, 3.0f); };
        auto sandBottom = [&](float px, float py)
        {
            const float y = (py - oy) / k, x = (px - ox) / k;
            const float top = 84.0f + 0.018f * (x - cx) * (x - cx); // mound
            if (y < top || y > 104) return 1e3f;
            return glass(px, py, 3.0f);
        };
        const auto sand = [&](float, float py) { return Mix(Rgb(250, 224, 160), Rgb(206, 158, 84), ((py - oy) / k - 44.0f) / 60.0f); };
        c.Fill(X(20), Y(40), X(108), Y(66), sandTop, sand);
        c.Fill(X(20), Y(80), X(108), Y(106), sandBottom, sand);
        Strokes(c, { { X(cx), Y(60), X(cx), Y(88) } }, 2.2f * k, Rgb(236, 206, 140));
        // glass highlight
        Strokes(c, { { X(46), Y(28), X(52), Y(50) }, { X(48), Y(78), X(44), Y(100) } }, 2.4f * k, Rgb(255, 255, 255, 0.55f));
        // brass posts and caps
        const auto brass = [&](float, float py) { return Mix(Rgb(232, 186, 96), Rgb(122, 78, 30), std::fmod((py - oy) / k, 128.0f) / 128.0f); };
        for (float px : { 20.0f, 108.0f })
            c.Fill(X(px - 5), Y(14), X(px + 5), Y(114), [&](float x, float y) { return SdRoundRect(x, y, X(px), Y(64), 3.2f * k, 48 * k, 2 * k); }, brass);
        for (float py : { 12.0f, 116.0f })
        {
            c.Fill(X(6), Y(py - 9), X(122), Y(py + 9), [&](float x, float y) { return SdRoundRect(x, y, X(64), Y(py), 56 * k, 7.5f * k, 3.5f * k); },
                [](float, float) { return Rgb(70, 42, 16); });
            c.Fill(X(6), Y(py - 9), X(122), Y(py + 9), [&](float x, float y) { return SdRoundRect(x, y, X(64), Y(py), 54 * k, 5.5f * k, 2.5f * k); },
                [&](float, float y) { return Mix(Rgb(240, 196, 104), Rgb(150, 98, 38), (y - Y(py - 6)) / (12 * k)); });
        }
    }

    // Step 14: a whole PlayStation-style (DualShock 4 shaped) controller of our own, drawn over the
    // Help screen's Xbox 360 picture (ratings.dds "controller", 350x253 at 640,365). the author: "switch the xbox
    // controller image to ps4 controller". Shapes: SDF unions; all art is ours.
    void DrawPsController(Canvas& c)
    {
        const float ox = 640, oy = 365, W = 350, H = 253;
        c.Clear(int(ox), int(oy), int(ox + W), int(oy + H));
        auto X = [&](float x) { return ox + x; };
        auto Y = [&](float y) { return oy + y; };
        // capsule (segment with radius) distance
        auto capsule = [&](float px, float py, float ax, float ay, float bx, float by, float r) { return SdSegment(px, py, X(ax), Y(ay), X(bx), Y(by)) - r; };
        auto body = [&](float px, float py, float inset)
        {
            float d = SdRoundRect(px, py, X(175), Y(92), 122 - inset, 58 - inset, 34 - inset);
            d = std::min(d, capsule(px, py, 92, 104, 66, 200, 42 - inset));   // left grip
            d = std::min(d, capsule(px, py, 258, 104, 284, 200, 42 - inset)); // right grip
            return d;
        };
        // shoulder buttons (behind the body)
        for (float sx : { 1.0f, -1.0f })
        {
            const float cx = 175 - sx * 100;
            c.Fill(X(cx - 44), Y(22), X(cx + 44), Y(52), [&](float px, float py) { return SdRoundRect(px, py, X(cx), Y(38), 38, 12, 10); },
                [&](float, float py) { return Mix(Rgb(70, 74, 86), Rgb(30, 32, 38), (py - Y(26)) / 24.0f); });
        }
        // shell: light rim, then the dark body with a soft vertical gradient
        c.Fill(X(0), Y(20), X(W), Y(H), [&](float px, float py) { return body(px, py, 0.0f); }, [](float, float) { return Rgb(120, 126, 140); });
        c.Fill(X(0), Y(20), X(W), Y(H), [&](float px, float py) { return body(px, py, 2.0f); },
            [&](float, float py) { return Mix(Rgb(54, 58, 70), Rgb(22, 24, 30), (py - Y(34)) / 190.0f); });
        // touchpad + light bar strip along its top edge
        c.Fill(X(115), Y(36), X(235), Y(104), [&](float px, float py) { return SdRoundRect(px, py, X(175), Y(70), 56, 31, 9); }, [](float, float) { return Rgb(96, 102, 116); });
        c.Fill(X(115), Y(36), X(235), Y(104), [&](float px, float py) { return SdRoundRect(px, py, X(175), Y(71), 54, 29, 8); },
            [&](float, float py) { return Mix(Rgb(44, 48, 58), Rgb(30, 33, 40), (py - Y(42)) / 58.0f); });
        c.Fill(X(130), Y(36), X(220), Y(42), [&](float px, float py) { return SdRoundRect(px, py, X(175), Y(39), 40, 1.6f, 1.6f); }, [](float, float) { return Rgb(90, 150, 255, 0.9f); });
        // D-pad (left): four arrow pads in a cross
        {
            const float cx = 88, cy = 84, a = 21, t = 10;
            c.Fill(X(cx - a - 3), Y(cy - a - 3), X(cx + a + 3), Y(cy + a + 3),
                [&](float px, float py) { return std::min(SdRoundRect(px, py, X(cx), Y(cy), a, t, 3), SdRoundRect(px, py, X(cx), Y(cy), t, a, 3)); },
                [](float, float) { return Rgb(18, 19, 23); });
            for (int k = 0; k < 4; k++)
            {
                const float dx = k == 0 ? 0.0f : k == 1 ? 1.0f : k == 2 ? 0.0f : -1.0f, dy = k == 0 ? -1.0f : k == 1 ? 0.0f : k == 2 ? 1.0f : 0.0f;
                const float bx = cx + dx * 12.5f, by = cy + dy * 12.5f;
                const float hw = dx != 0 ? 8.0f : 7.0f, hh = dy != 0 ? 8.0f : 7.0f;
                ButtonCap(c, X(bx - hw), Y(by - hh), X(bx + hw), Y(by + hh), 3);
                // small arrow mark
                const float m = 3.2f;
                Strokes(c, { { X(bx - dy * m - dx * m * 0.6f), Y(by + dx * m - dy * m * 0.6f), X(bx + dx * m * 0.8f), Y(by + dy * m * 0.8f) },
                             { X(bx + dy * m - dx * m * 0.6f), Y(by - dx * m - dy * m * 0.6f), X(bx + dx * m * 0.8f), Y(by + dy * m * 0.8f) } }, 1.4f, Rgb(200, 204, 214));
            }
        }
        // face buttons (right)
        {
            const float cx = 262, cy = 84, d = 21, r = 10.5f;
            struct { float dx, dy; Face f; } fb[] = { { 0, -1, Face::Triangle }, { 1, 0, Face::Circle }, { 0, 1, Face::Cross }, { -1, 0, Face::Square } };
            for (auto& b : fb)
                FaceButton(c, X(cx + b.dx * d - r), Y(cy + b.dy * d - r), r * 2, r * 2, b.f);
        }
        // Share / Options (small pills beside the touchpad), PS button between the sticks
        Pill(c, X(100), Y(36), 22, 16, false);
        Pill(c, X(228), Y(36), 22, 16, true);
        ButtonCap(c, X(175 - 8), Y(138 - 8), X(175 + 8), Y(138 + 8), 8);
        c.Fill(X(165), Y(128), X(186), Y(149), [&](float px, float py) { return std::abs(SdCircle(px, py, X(175), Y(138), 3.8f)) - 0.8f; },
            [](float, float) { return Rgb(220, 222, 230, 0.9f); });
        // analog sticks: base well, cap with a concave ring
        for (float sx : { 132.0f, 218.0f })
        {
            const float sy = 136;
            c.Fill(X(sx - 26), Y(sy - 26), X(sx + 26), Y(sy + 26), [&](float px, float py) { return SdCircle(px, py, X(sx), Y(sy), 24); }, [](float, float) { return Rgb(14, 15, 18); });
            c.Fill(X(sx - 22), Y(sy - 22), X(sx + 22), Y(sy + 22), [&](float px, float py) { return SdCircle(px, py, X(sx), Y(sy), 19); },
                [&](float, float py) { return Mix(Rgb(84, 88, 100), Rgb(36, 38, 46), (py - Y(sy - 19)) / 38.0f); });
            c.Fill(X(sx - 22), Y(sy - 22), X(sx + 22), Y(sy + 22), [&](float px, float py) { return std::abs(SdCircle(px, py, X(sx), Y(sy), 13)) - 1.2f; },
                [](float, float) { return Rgb(24, 25, 30, 0.85f); });
        }
    }
}

bool ButtonGlyphs::Patch(const uint8_t* dds, uint32_t size, bool playstation, bool pcInterface, std::vector<uint8_t>& bgra, uint32_t& width, uint32_t& height,
    bool decodeAlways, const uint8_t* hiresRgba, uint32_t hiresSize)
{
    if (!playstation && !pcInterface && !decodeAlways)
        return false;
    if (size != 1048704 || memcmp(dds, "DDS ", 4) != 0 || memcmp(dds + 84, "DXT3", 4) != 0)
        return false;

    enum Atlas { Widgets, Widgets1, Ratings, Other };
    const uint64_t hash = Fnv1a64(dds, size);
    Atlas atlas = hash == 0x1CABC20191F8D9CAull ? Widgets : hash == 0xAC011F3995104083ull ? Widgets1 : hash == 0x5B26195A17FCF43Eull ? Ratings : Other;
    if (atlas == Other || (!playstation && atlas != Ratings && !decodeAlways))
        return false;

    // Step 22: an AI-upscaled copy of the atlas (RGBA, hiresSize x hiresSize = 1024 * S) is the base when
    // present; our drawing (glyphs, controller) then happens at that resolution (Canvas::s).
    const int S = (hiresRgba && hiresSize >= 2048 && hiresSize % 1024 == 0) ? int(hiresSize / 1024) : 1;
    width = height = 1024u * S;
    Canvas c(1024 * S, 1024 * S);
    c.s = float(S);
    if (S > 1)
    {
        ParallelRange(size_t(c.w) * c.h * 4, [&](size_t b, size_t e) {
            for (size_t i = b; i < e; i++)
                c.px[i] = hiresRgba[i] * (1.0f / 255.0f);
        });
    }
    else
    {
        // Step 9b: decoded atlases are kept (the button pictures switch between pad and keyboard often)
        static std::mutex s_cacheMutex;
        static std::unordered_map<uint64_t, std::vector<float>> s_decoded;
        std::lock_guard lock(s_cacheMutex);
        auto& cached = s_decoded[hash];
        if (cached.empty())
        {
            DecodeDxt3(dds + 128, 1024, 1024, c);
            cached = c.px;
        }
        else
        {
            c.px = cached;
        }
    }
    const bool repaint = playstation || g_keyPainter != nullptr;

    static const Rect widgets1[] =
    {
        { 907, 654, 21, 21, Kind::Cross },    // a_button
        { 861, 654, 21, 21, Kind::Circle },   // b_button
        { 884, 654, 21, 21, Kind::Square },   // button_x
        { 838, 654, 21, 21, Kind::Triangle }, // y_button
        { 547, 995, 40, 24, Kind::L1 },       // left_bumper
        { 505, 995, 40, 24, Kind::R1 },       // right_bumper
        { 992, 1, 26, 40, Kind::L2 },         // left_trigger
        { 288, 942, 29, 22, Kind::Options },  // start_button
        { 319, 942, 29, 22, Kind::Create },   // back_button
    };
    static const Rect widgets[] =
    {
        { 976, 582, 26, 40, Kind::R2 },       // right_trigger
    };

    const char* name = "ratings";
    if (atlas == Widgets1) { if (repaint) for (auto& r : widgets1) DrawKind(c, r, playstation); name = "widgets1"; }
    else if (atlas == Widgets) { if (repaint) for (auto& r : widgets) DrawKind(c, r, playstation); name = "widgets"; }
    else
    {
        if (playstation)
            DrawPsController(c); // Step 14 (was PatchControllerPicture: PS buttons on the Xbox 360 picture)
        if (pcInterface)
            c.Clear(0, 0, 640, 360); // "xbox_live_arcade" logo of the startup splash screen
    }

    if (atlas == Ratings && S == 1)
    {
        // Step 19 (no AI-upscaled copy): the startup rating logo (ratings "rating_esrb", 400x239 at 0,360) is shown about 4x
        // magnified at 4K and looked blocky. The ratings atlas becomes 4x as large on the host (the game
        // still sees 1024x1024; UVs are unchanged): bilinear everywhere, and the black / white logo is
        // upsampled with Catmull-Rom and its edges re-sharpened (the logo is pure black / white art).
        constexpr int S = 4, N = 1024 * S;
        Canvas big(N, N);
        auto texel = [&](int x, int y, int ch) { x = std::clamp(x, 0, 1023); y = std::clamp(y, 0, 1023); return c.px[(size_t(y) * 1024 + x) * 4 + ch]; };
        for (int y = 0; y < N; y++)
        {
            const float fy = (y + 0.5f) / S - 0.5f;
            const int y0 = int(std::floor(fy));
            const float ty = fy - y0;
            for (int x = 0; x < N; x++)
            {
                const float fx = (x + 0.5f) / S - 0.5f;
                const int x0 = int(std::floor(fx));
                const float tx = fx - x0;
                float* d = &big.px[(size_t(y) * N + x) * 4];
                // premultiplied bilinear
                float acc[4] = {};
                const float w[4] = { (1 - tx) * (1 - ty), tx * (1 - ty), (1 - tx) * ty, tx * ty };
                const int ox[4] = { 0, 1, 0, 1 }, oy[4] = { 0, 0, 1, 1 };
                for (int k = 0; k < 4; k++)
                {
                    const float a = texel(x0 + ox[k], y0 + oy[k], 3);
                    for (int ch = 0; ch < 3; ch++) acc[ch] += w[k] * a * texel(x0 + ox[k], y0 + oy[k], ch);
                    acc[3] += w[k] * a;
                }
                d[3] = acc[3];
                for (int ch = 0; ch < 3; ch++) d[ch] = acc[3] > 1e-4f ? acc[ch] / acc[3] : 0.0f;
            }
        }
        // the logo: Catmull-Rom + edge sharpening (opaque, so no alpha weighting needed)
        auto cr = [](float t, float a, float b, float c2, float d2)
        {
            return 0.5f * (2 * b + (-a + c2) * t + (2 * a - 5 * b + 4 * c2 - d2) * t * t + (-a + 3 * b - 3 * c2 + d2) * t * t * t);
        };
        const int lx0 = 0, ly0 = 360, lw = 400, lh = 239;
        for (int y = ly0 * S; y < (ly0 + lh) * S; y++)
        {
            const float fy = (y + 0.5f) / S - 0.5f;
            const int iy = int(std::floor(fy));
            const float ty = fy - iy;
            for (int x = lx0 * S; x < (lx0 + lw) * S; x++)
            {
                const float fx = (x + 0.5f) / S - 0.5f;
                const int ix = int(std::floor(fx));
                const float tx = fx - ix;
                float* d = &big.px[(size_t(y) * N + x) * 4];
                for (int ch = 0; ch < 3; ch++)
                {
                    float rows[4];
                    for (int j = 0; j < 4; j++)
                    {
                        auto t = [&](int dx) { return texel(std::clamp(ix + dx, lx0, lx0 + lw - 1), std::clamp(iy - 1 + j, ly0, ly0 + lh - 1), ch); };
                        rows[j] = cr(tx, t(-1), t(0), t(1), t(2));
                    }
                    const float v = std::clamp(cr(ty, rows[0], rows[1], rows[2], rows[3]), 0.0f, 1.0f);
                    const float s = std::clamp((v - 0.26f) / 0.48f, 0.0f, 1.0f);
                    d[ch] = s * s * (3 - 2 * s);
                }
                d[3] = 1.0f;
            }
        }
        ToBgra(big, bgra);
        width = height = N;
        LOGFN("[ui] {}.dds patched ({}{}), {}x{} on the host (sharp rating logo)", name, playstation ? "PlayStation glyphs" : "Xbox glyphs",
            pcInterface ? ", Xbox LIVE Arcade logo removed" : "", N, N);
        return true;
    }

    ToBgra(c, bgra);
    if (S > 1)
        LOGFN("[ui] {}.dds: AI-upscaled copy {}x{} used", name, c.w, c.h);
    LOGFN("[ui] {}.dds patched ({}{})", name, playstation ? "PlayStation glyphs" : "Xbox glyphs", pcInterface && atlas == Ratings ? ", Xbox LIVE Arcade logo removed" : "");
    return true;
}

void ButtonGlyphs::SetKeyPainter(KeyPainter painter)
{
    g_keyPainter = painter;
}

void ButtonGlyphs::DrawTestSheet(std::vector<uint8_t>& bgra, uint32_t& width, uint32_t& height)
{
    width = 320;
    height = 64;
    Canvas c{ int(width), int(height) };
    c.Fill(0, 0, float(width), float(height), [](float, float) { return -1.0f; }, [](float, float) { return Rgb(40, 30, 20); });
    const Rect rects[] =
    {
        { 4, 4, 21, 21, Kind::Cross }, { 28, 4, 21, 21, Kind::Circle }, { 52, 4, 21, 21, Kind::Square }, { 76, 4, 21, 21, Kind::Triangle },
        { 100, 4, 40, 24, Kind::L1 }, { 144, 4, 40, 24, Kind::R1 }, { 188, 4, 26, 40, Kind::L2 }, { 218, 4, 26, 40, Kind::R2 },
        { 248, 4, 29, 22, Kind::Options }, { 282, 4, 29, 22, Kind::Create },
    };
    for (auto& r : rects)
    {
        Canvas tmp(r.w, r.h);
        Rect local = r; local.x = 0; local.y = 0;
        DrawKind(tmp, local);
        for (int y = 0; y < r.h; y++)
            for (int x = 0; x < r.w; x++)
            {
                const float* s = &tmp.px[(size_t(y) * r.w + x) * 4];
                c.Blend(r.x + x, r.y + y, { s[0], s[1], s[2], 1.0f }, s[3]);
            }
    }
    ToBgra(c, bgra);
}
