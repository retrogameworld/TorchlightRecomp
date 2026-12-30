// Step 9b - on-screen text entry. See text_entry.h.
#include <stdafx.h>
#include "text_entry.h"
#include "ui_style.h"
#include "settings_menu.h"
#include <hid/hid.h>
#include <hid/kbm_input.h>
#include <user/config.h>
#include <os/logger.h>

namespace
{
    enum class KeyAction { Char, Shift, Space, Backspace, Done, Cancel };
    struct Key { int row, col, span; const char* label; KeyAction action; };

    const Key kKeys[] =
    {
        { 0, 0, 1, "1", KeyAction::Char }, { 0, 1, 1, "2", KeyAction::Char }, { 0, 2, 1, "3", KeyAction::Char }, { 0, 3, 1, "4", KeyAction::Char },
        { 0, 4, 1, "5", KeyAction::Char }, { 0, 5, 1, "6", KeyAction::Char }, { 0, 6, 1, "7", KeyAction::Char }, { 0, 7, 1, "8", KeyAction::Char },
        { 0, 8, 1, "9", KeyAction::Char }, { 0, 9, 1, "0", KeyAction::Char },
        { 1, 0, 1, "q", KeyAction::Char }, { 1, 1, 1, "w", KeyAction::Char }, { 1, 2, 1, "e", KeyAction::Char }, { 1, 3, 1, "r", KeyAction::Char },
        { 1, 4, 1, "t", KeyAction::Char }, { 1, 5, 1, "y", KeyAction::Char }, { 1, 6, 1, "u", KeyAction::Char }, { 1, 7, 1, "i", KeyAction::Char },
        { 1, 8, 1, "o", KeyAction::Char }, { 1, 9, 1, "p", KeyAction::Char },
        { 2, 0, 1, "a", KeyAction::Char }, { 2, 1, 1, "s", KeyAction::Char }, { 2, 2, 1, "d", KeyAction::Char }, { 2, 3, 1, "f", KeyAction::Char },
        { 2, 4, 1, "g", KeyAction::Char }, { 2, 5, 1, "h", KeyAction::Char }, { 2, 6, 1, "j", KeyAction::Char }, { 2, 7, 1, "k", KeyAction::Char },
        { 2, 8, 1, "l", KeyAction::Char }, { 2, 9, 1, "-", KeyAction::Char },
        { 3, 0, 1, "z", KeyAction::Char }, { 3, 1, 1, "x", KeyAction::Char }, { 3, 2, 1, "c", KeyAction::Char }, { 3, 3, 1, "v", KeyAction::Char },
        { 3, 4, 1, "b", KeyAction::Char }, { 3, 5, 1, "n", KeyAction::Char }, { 3, 6, 1, "m", KeyAction::Char }, { 3, 7, 1, "'", KeyAction::Char },
        { 3, 8, 1, ".", KeyAction::Char }, { 3, 9, 1, "!", KeyAction::Char },
        // Step 15: a Cancel key (keeps the old name), so the box can be left without typing
        { 4, 0, 2, "Shift", KeyAction::Shift }, { 4, 2, 2, "Space", KeyAction::Space }, { 4, 4, 2, "Delete", KeyAction::Backspace },
        { 4, 6, 2, "Cancel", KeyAction::Cancel }, { 4, 8, 2, "Done", KeyAction::Done },
    };
    constexpr int kKeyCount = int(std::size(kKeys));

    std::mutex g_mutex;
    std::atomic<bool> g_open{ false };
    std::u16string g_title, g_description, g_default, g_text;
    uint32_t g_maxLength = 15;
    std::function<void(bool, const std::u16string&)> g_done;
    bool g_shift = true;
    int g_selected = 10; // 'q'
    double g_openTime = 0;
    bool g_justOpened = false;
    uint16_t g_prevButtons = 0;
    int g_heldDir = 0;
    double g_repeatAt = 0;
    float g_pressFlash = -1; double g_pressTime = 0;

    std::string ToUtf8(const std::u16string& s)
    {
        std::string r;
        for (char16_t c : s)
        {
            if (c < 0x80) r += char(c);
            else if (c < 0x800) { r += char(0xC0 | (c >> 6)); r += char(0x80 | (c & 0x3F)); }
            else { r += char(0xE0 | (c >> 12)); r += char(0x80 | ((c >> 6) & 0x3F)); r += char(0x80 | (c & 0x3F)); }
        }
        return r;
    }

    std::u16string FromUtf8(const std::string& s)
    {
        std::u16string r;
        for (size_t i = 0; i < s.size();)
        {
            uint32_t c = uint8_t(s[i]);
            int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
            c &= extra ? (0x3F >> extra) : 0x7F;
            for (int k = 1; k <= extra && i + k < s.size(); k++) c = (c << 6) | (uint8_t(s[i + k]) & 0x3F);
            i += 1 + extra;
            if (c >= 0x20 && c < 0xFFFF && c != 0x7F) r += char16_t(c);
        }
        return r;
    }

    void Finish(bool ok)
    {
        std::function<void(bool, const std::u16string&)> done;
        std::u16string text = g_text;
        if (!ok) text = g_default;
        while (!text.empty() && text.back() == u' ') text.pop_back();
        while (!text.empty() && text.front() == u' ') text.erase(0, 1);
        if (text.empty()) text = g_default;
        done = std::move(g_done);
        g_done = nullptr;
        g_open = false;
        KbmInput::SetTextCapture(false);
        SettingsMenu::BlockUntilRelease();
        LOGFN("[ui] text entry {}: \"{}\"", ok ? "done" : "cancelled", ToUtf8(text));
        if (done)
            done(ok, text);
    }

    void Type(const std::u16string& s)
    {
        for (char16_t c : s)
            if (g_text.size() < g_maxLength)
                g_text += c;
    }

    void Activate(int index)
    {
        const Key& k = kKeys[index];
        g_pressFlash = float(index);
        g_pressTime = 0;
        switch (k.action)
        {
        case KeyAction::Char:
        {
            char16_t c = char16_t(k.label[0]);
            if (g_shift && c >= u'a' && c <= u'z') c = char16_t(c - 32);
            Type(std::u16string(1, c));
            if (g_shift && k.label[0] >= 'a' && k.label[0] <= 'z') g_shift = false;
            break;
        }
        case KeyAction::Shift: g_shift = !g_shift; break;
        case KeyAction::Space: Type(u" "); break;
        case KeyAction::Backspace: if (!g_text.empty()) g_text.pop_back(); if (g_text.empty()) g_shift = true; break;
        case KeyAction::Done: Finish(true); break;
        case KeyAction::Cancel: Finish(false); break;
        }
    }

    int FindKey(int row, float colCenter)
    {
        int best = -1;
        float bestD = 1e9f;
        for (int i = 0; i < kKeyCount; i++)
        {
            if (kKeys[i].row != row) continue;
            const float c = kKeys[i].col + kKeys[i].span * 0.5f;
            const float d = std::abs(c - colCenter);
            if (d < bestD) { bestD = d; best = i; }
        }
        return best;
    }

    void MoveSel(int dir)
    {
        const Key& k = kKeys[g_selected];
        const float center = k.col + k.span * 0.5f;
        if (dir == -2 || dir == 2)
        {
            const int row = (k.row + (dir > 0 ? 1 : -1) + 5) % 5;
            const int f = FindKey(row, center);
            if (f >= 0) g_selected = f;
        }
        else
        {
            // next key in the row (wraps)
            std::vector<int> row;
            for (int i = 0; i < kKeyCount; i++) if (kKeys[i].row == k.row) row.push_back(i);
            auto it = std::find(row.begin(), row.end(), g_selected);
            int pos = int(it - row.begin());
            pos = (pos + dir + int(row.size())) % int(row.size());
            g_selected = row[pos];
        }
    }

    void HandlePad(double now)
    {
        XAMINPUT_GAMEPAD pad;
        hid::GetRawPad(pad);
        uint16_t b = pad.wButtons;
        if (pad.sThumbLY > 16000) b |= XAMINPUT_GAMEPAD_DPAD_UP;
        if (pad.sThumbLY < -16000) b |= XAMINPUT_GAMEPAD_DPAD_DOWN;
        if (pad.sThumbLX > 16000) b |= XAMINPUT_GAMEPAD_DPAD_RIGHT;
        if (pad.sThumbLX < -16000) b |= XAMINPUT_GAMEPAD_DPAD_LEFT;
        if (g_justOpened)
        {
            g_prevButtons = b; // buttons still held from opening the box do nothing
            g_justOpened = false;
            g_heldDir = 0;
            return;
        }
        const uint16_t pressed = b & ~g_prevButtons;
        g_prevButtons = b;

        if (pressed & XAMINPUT_GAMEPAD_START) { Finish(true); return; }
        if (pressed & XAMINPUT_GAMEPAD_BACK) { Finish(false); return; }
        if (pressed & XAMINPUT_GAMEPAD_A) { Activate(g_selected); if (!g_open) return; }
        if (pressed & XAMINPUT_GAMEPAD_B) { if (!g_text.empty()) g_text.pop_back(); if (g_text.empty()) g_shift = true; }
        if (pressed & XAMINPUT_GAMEPAD_Y) Type(u" ");
        if (pressed & XAMINPUT_GAMEPAD_X) g_shift = !g_shift;

        int dir = 0;
        if (b & XAMINPUT_GAMEPAD_DPAD_UP) dir = -2;
        else if (b & XAMINPUT_GAMEPAD_DPAD_DOWN) dir = 2;
        else if (b & XAMINPUT_GAMEPAD_DPAD_LEFT) dir = -1;
        else if (b & XAMINPUT_GAMEPAD_DPAD_RIGHT) dir = 1;
        bool fire = false;
        if (dir != g_heldDir)
        {
            g_heldDir = dir;
            if (dir) { fire = true; g_repeatAt = now + 0.4; }
        }
        else if (dir && now >= g_repeatAt)
        {
            fire = true;
            g_repeatAt = now + 0.12;
        }
        if (fire)
            MoveSel(dir);
    }
}

bool TextEntry::Begin(std::u16string title, std::u16string description, std::u16string defaultText, uint32_t maxLength,
    std::function<void(bool ok, const std::u16string& text)> done)
{
    std::lock_guard lock(g_mutex);
    if (g_open)
        return false;
    g_title = std::move(title);
    g_description = std::move(description);
    g_default = std::move(defaultText);
    g_text = g_default;
    g_maxLength = std::clamp<uint32_t>(maxLength, 1, 40);
    if (g_text.size() > g_maxLength) g_text.resize(g_maxLength);
    g_done = std::move(done);
    g_shift = g_text.empty();
    g_selected = 10;
    g_justOpened = true;
    g_openTime = -1;
    KbmInput::SetTextCapture(true);
    g_open = true;
    LOGFN("[ui] text entry opened: \"{}\" (default \"{}\", max {})", ToUtf8(g_title), ToUtf8(g_default), g_maxLength);
    return true;
}

bool TextEntry::IsOpen()
{
    return g_open;
}

void TextEntry::Draw(ImDrawList* dl, float W, float H, float u, double now)
{
    std::lock_guard lock(g_mutex);
    if (!g_open)
        return;
    if (g_openTime < 0) g_openTime = now;
    const bool inputAllowed = !SettingsMenu::IsOpen();

    // ---- input ----
    if (inputAllowed)
    {
        for (auto& e : KbmInput::TakeTextEvents())
        {
            if (!g_open) break;
            if (!e.text.empty())
            {
                Type(FromUtf8(e.text));
                g_shift = false;
            }
            else if (e.key == KbmInput::EditKey::Backspace) { if (!g_text.empty()) g_text.pop_back(); }
            else if (e.key == KbmInput::EditKey::Enter) Finish(true);
            else if (e.key == KbmInput::EditKey::Escape) Finish(false);
        }
        if (g_open)
            HandlePad(now);
    }
    if (!g_open)
        return;

    // ---- layout ----
    const float anim = float(std::clamp((now - g_openTime) / 0.15, 0.0, 1.0));
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(0, 0, 0, int(150 * anim)));
    const float keyW = 66 * u, keyH = 50 * u, gap = 7 * u;
    const float gridW = 10 * keyW + 9 * gap, gridH = 5 * keyH + 4 * gap;
    const float panelW = gridW + 100 * u, panelH = 236 * u + gridH + 70 * u;
    const float px = (W - panelW) * 0.5f, py = std::max(4 * u, (H - panelH) * 0.5f);
    UiStyle::Panel(dl, ImVec2(px, py), ImVec2(px + panelW, py + panelH), u);

    ImFont* large = UiStyle::Large();
    ImFont* body = UiStyle::Body();
    ImFont* smallFont = UiStyle::Small();
    const std::string title = g_title.empty() ? std::string("Enter Name") : ToUtf8(g_title);
    {
        const float ts = large->FontSize * 0.8f;
        ImVec2 sz = large->CalcTextSizeA(ts, FLT_MAX, 0, title.c_str());
        UiStyle::TextShadow(dl, large, ts, ImVec2(px + (panelW - sz.x) * 0.5f, py + 16 * u), UiStyle::Title, title.c_str(), u);
    }
    if (!g_description.empty())
    {
        const std::string d = ToUtf8(g_description);
        ImVec2 sz = smallFont->CalcTextSizeA(smallFont->FontSize, FLT_MAX, panelW - 100 * u, d.c_str());
        dl->AddText(smallFont, smallFont->FontSize, ImVec2(px + (panelW - std::min(sz.x, panelW - 100 * u)) * 0.5f, py + 66 * u), UiStyle::Help, d.c_str(), nullptr, panelW - 100 * u);
    }

    // text box
    const float bx0 = px + 70 * u, bx1 = px + panelW - 70 * u, by0 = py + 104 * u, by1 = by0 + 58 * u;
    dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), IM_COL32(12, 9, 6, 240), 4 * u);
    dl->AddRect(ImVec2(bx0, by0), ImVec2(bx1, by1), UiStyle::Gold, 4 * u, 0, 2 * u);
    {
        const std::string t = ToUtf8(g_text);
        const float fs = body->FontSize * 1.25f;
        ImVec2 sz = body->CalcTextSizeA(fs, FLT_MAX, 0, t.c_str());
        const float tx = (bx0 + bx1 - sz.x) * 0.5f, ty = (by0 + by1 - fs) * 0.5f;
        UiStyle::TextShadow(dl, body, fs, ImVec2(tx, ty), UiStyle::Value, t.c_str(), u);
        if (std::fmod(now - g_openTime, 1.0) < 0.55)
            dl->AddRectFilled(ImVec2(tx + sz.x + 3 * u, ty + 4 * u), ImVec2(tx + sz.x + 6 * u, ty + fs - 2 * u), UiStyle::Value);
        const std::string count = fmt::format("{}/{}", g_text.size(), g_maxLength);
        ImVec2 cs = smallFont->CalcTextSizeA(smallFont->FontSize, FLT_MAX, 0, count.c_str());
        dl->AddText(smallFont, smallFont->FontSize, ImVec2(bx1 - cs.x - 10 * u, by1 + 6 * u), UiStyle::TextDim, count.c_str());
    }

    // keys
    const float gx = px + (panelW - gridW) * 0.5f, gy = py + 196 * u;
    auto mouse = KbmInput::TakeOverlayMouse();
    const float mx = mouse.x * W / 1280.0f, my = mouse.y * H / 720.0f;
    int hovered = -1;
    for (int i = 0; i < kKeyCount; i++)
    {
        const Key& k = kKeys[i];
        const float x0 = gx + k.col * (keyW + gap), y0 = gy + k.row * (keyH + gap);
        const float x1 = x0 + k.span * keyW + (k.span - 1) * gap, y1 = y0 + keyH;
        if (mouse.x >= 0 && mx >= x0 && mx <= x1 && my >= y0 && my <= y1)
        {
            hovered = i;
            if (mouse.moved || mouse.leftClicks) g_selected = i;
        }
        const bool sel = i == g_selected;
        if (sel)
            UiStyle::Highlight(dl, ImVec2(x0, y0), ImVec2(x1, y1), u);
        else
        {
            dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(66, 48, 32, 240), IM_COL32(66, 48, 32, 240), IM_COL32(30, 22, 15, 240), IM_COL32(30, 22, 15, 240));
            dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), UiStyle::GoldDark, 3 * u, 0, 1.5f * u);
        }
        std::string label = k.label;
        if (k.action == KeyAction::Char && g_shift && label[0] >= 'a' && label[0] <= 'z') label[0] = char(label[0] - 32);
        const bool special = k.action != KeyAction::Char;
        ImFont* f = special ? smallFont : body;
        const float fs = special ? smallFont->FontSize : body->FontSize * 1.1f;
        ImVec2 sz = f->CalcTextSizeA(fs, FLT_MAX, 0, label.c_str());
        ImU32 col = sel ? UiStyle::Value : UiStyle::Text;
        if (k.action == KeyAction::Shift && g_shift) col = UiStyle::Status;
        UiStyle::TextShadow(dl, f, fs, ImVec2((x0 + x1 - sz.x) * 0.5f, (y0 + y1 - fs) * 0.5f), col, label.c_str(), u);
    }
    if (inputAllowed)
    {
        if (mouse.leftClicks && hovered >= 0) Activate(hovered);
        if (g_open && mouse.rightClicks && !g_text.empty()) g_text.pop_back();
    }
    if (!g_open)
        return;

    // hints
    float x = px + panelW - 40 * u;
    const float hy = py + panelH - 34 * u;
    UiStyle::Hint(dl, x, hy, 4, "Enter", "Done", u);
    UiStyle::Hint(dl, x, hy, 3, nullptr, "Space", u);
    UiStyle::Hint(dl, x, hy, 1, "Bksp", "Delete", u);
    UiStyle::Hint(dl, x, hy, 0, "Click", "Type", u);
    if (Config::KeyboardMouse) // Step 15: controller only - no keyboard hint
    {
        const char* keys = "Type on the keyboard    Esc = cancel";
        dl->AddText(smallFont, smallFont->FontSize * 0.85f, ImVec2(px + 44 * u, hy - smallFont->FontSize * 0.45f), UiStyle::TextDim, keys);
    }
}
