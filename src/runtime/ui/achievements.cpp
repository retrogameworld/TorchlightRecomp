// Step 9b - local achievements. See achievements.h.
#include <stdafx.h>
#include "achievements.h"
#include "ui_style.h"
#include "settings_menu.h"
#include <hid/hid.h>
#include <hid/kbm_input.h>
#include <kernel/memory.h>
#include <kernel/xam.h>
#include <kernel/xex_loader.h>
#include <user/paths.h>
#include <user/config.h>
#include <os/logger.h>
#include <deque>
#include <stb_image.h> // implementation (PNG only) is in user/pc_overrides.cpp

uint32_t RtlImageXexHeaderField(uint32_t headerBase, uint32_t key);

namespace
{
    constexpr uint64_t kProfileXuid = 0xE000000000BABE01ull; // the offline profile "Player" (kernel/xam.cpp)

    struct Info
    {
        uint32_t id = 0;
        uint32_t points = 0;
        uint32_t imageId = 0;
        std::string name, description;
        std::vector<uint8_t> png;
    };

    std::mutex g_mutex;
    bool g_loaded = false;
    std::vector<Info> g_list;                    // sorted by id
    std::map<uint32_t, int64_t> g_unlocked;      // id -> unix time
    struct Toast { uint32_t id; double start; };
    std::deque<Toast> g_toasts;
    std::atomic<bool> g_listOpen{ false };
    bool g_listJustOpened = false;
    double g_listOpenTime = -1;
    int g_selected = 0, g_scroll = 0;
    uint16_t g_prevButtons = 0;
    int g_heldDir = 0;
    double g_repeatAt = 0;

    uint16_t BE16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
    uint32_t BE32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
    uint64_t BE64(const uint8_t* p) { return uint64_t(BE32(p)) << 32 | BE32(p + 4); }

    std::filesystem::path StorePath()
    {
        return GetUserPath() / "achievements" / fmt::format("{:016X}.txt", kProfileXuid);
    }

    // The title's XDBF (achievements, strings, images) is the XEX resource named after the title id.
    const uint8_t* FindXdbf(uint32_t& size)
    {
        const uint32_t info = RtlImageXexHeaderField(g_xex.headerGuest, 0x000002FF);
        if (info)
        {
            const uint8_t* p = (const uint8_t*)g_memory.Translate(info);
            const uint32_t total = BE32(p);
            for (uint32_t off = 4; off + 16 <= total; off += 16)
            {
                const uint32_t addr = BE32(p + off + 8), len = BE32(p + off + 12);
                const uint8_t* d = (const uint8_t*)g_memory.Translate(addr);
                if (addr && len > 24 && memcmp(d, "XDBF", 4) == 0)
                {
                    size = len;
                    LOGFN("[ach] title data (XDBF) resource \"{}\" at 0x{:08X}, {} bytes", std::string((const char*)p + off, strnlen((const char*)p + off, 8)), addr, len);
                    return d;
                }
            }
        }
        // fallback: search the loaded image
        const uint8_t* base = (const uint8_t*)g_memory.Translate(g_xex.imageBase);
        for (uint32_t off = 0; off + 24 < g_xex.imageSize; off += 4)
            if (base[off] == 'X' && memcmp(base + off, "XDBF", 4) == 0 && BE32(base + off + 4) == 0x10000)
            {
                size = g_xex.imageSize - off;
                LOGFN("[ach] title data (XDBF) found by search at 0x{:08X}", g_xex.imageBase + off);
                return base + off;
            }
        return nullptr;
    }

    void LoadLocked()
    {
        if (g_loaded)
            return;
        g_loaded = true;
        uint32_t size = 0;
        const uint8_t* x = g_xex.imageBase ? FindXdbf(size) : nullptr;
        if (x)
        {
            const uint32_t tableLen = BE32(x + 8), count = BE32(x + 12), freeLen = BE32(x + 16);
            const size_t dataBase = 24 + size_t(tableLen) * 18 + size_t(freeLen) * 8;
            std::map<std::pair<uint16_t, uint64_t>, std::pair<const uint8_t*, uint32_t>> entries;
            for (uint32_t i = 0; i < count && i < tableLen; i++)
            {
                const uint8_t* e = x + 24 + i * 18;
                const uint32_t off = BE32(e + 10), len = BE32(e + 14);
                if (dataBase + off + len <= size)
                    entries[{ BE16(e), BE64(e + 2) }] = { x + dataBase + off, len };
            }
            std::map<uint16_t, std::string> strings;
            if (auto it = entries.find({ 3, 1 }); it != entries.end() && it->second.second > 14 && memcmp(it->second.first, "XSTR", 4) == 0)
            {
                const uint8_t* s = it->second.first;
                const uint32_t n = BE16(s + 12);
                size_t p = 14;
                for (uint32_t i = 0; i < n && p + 4 <= it->second.second; i++)
                {
                    const uint16_t sid = BE16(s + p), len = BE16(s + p + 2);
                    p += 4;
                    if (p + len > it->second.second) break;
                    strings[sid] = std::string((const char*)s + p, len);
                    p += len;
                }
            }
            if (auto it = entries.find({ 1, 0x58414348 }); it != entries.end() && memcmp(it->second.first, "XACH", 4) == 0)
            {
                const uint8_t* a = it->second.first;
                const uint32_t n = BE16(a + 12);
                for (uint32_t i = 0; i < n && 14 + (i + 1) * 0x24 <= it->second.second; i++)
                {
                    const uint8_t* e = a + 14 + i * 0x24;
                    Info info;
                    info.id = BE16(e);
                    info.name = strings[BE16(e + 2)];
                    info.description = strings[BE16(e + 4)];
                    info.imageId = BE32(e + 8);
                    info.points = BE16(e + 12);
                    if (auto img = entries.find({ 2, info.imageId }); img != entries.end())
                        info.png.assign(img->second.first, img->second.first + img->second.second);
                    g_list.push_back(std::move(info));
                }
            }
            std::sort(g_list.begin(), g_list.end(), [](const Info& a, const Info& b) { return a.id < b.id; });
            LOGFN("[ach] {} achievements in the title data ({} strings)", g_list.size(), strings.size());
        }
        else
        {
            LOGFN_WARNING("[ach] no XDBF title data found in default.xex");
        }

        std::ifstream in(StorePath());
        uint32_t id;
        int64_t t;
        while (in >> id >> t)
            g_unlocked[id] = t;
        if (!g_unlocked.empty())
            LOGFN("[ach] {} unlocked achievements loaded from {}", g_unlocked.size(), (const char*)StorePath().u8string().c_str());
    }

    void SaveLocked()
    {
        std::error_code ec;
        std::filesystem::create_directories(StorePath().parent_path(), ec);
        const auto tmp = StorePath().string() + ".new";
        {
            std::ofstream out(tmp, std::ios::trunc);
            for (auto& [id, t] : g_unlocked)
                out << id << " " << t << "\n";
        }
        std::filesystem::rename(tmp, StorePath(), ec);
        if (ec)
            LOGFN_WARNING("[ach] could not save {}: {}", (const char*)StorePath().u8string().c_str(), ec.message());
    }

    const Info* Find(uint32_t id)
    {
        for (auto& i : g_list)
            if (i.id == id)
                return &i;
        return nullptr;
    }

    int IndexOf(uint32_t id)
    {
        for (size_t i = 0; i < g_list.size(); i++)
            if (g_list[i].id == id)
                return int(i);
        return -1;
    }

    void Icon(ImDrawList* dl, int index, bool gray, ImVec2 p0, float size, float u)
    {
        ImVec2 uv0, uv1;
        dl->AddRectFilled(ImVec2(p0.x - 2 * u, p0.y - 2 * u), ImVec2(p0.x + size + 2 * u, p0.y + size + 2 * u), gray ? UiStyle::GoldDark : UiStyle::Gold, 3 * u);
        if (index >= 0 && UiStyle::IconUV(index, gray, uv0, uv1))
            dl->AddImage(UiStyle::AtlasTexture(), p0, ImVec2(p0.x + size, p0.y + size), uv0, uv1, gray ? IM_COL32(170, 170, 170, 255) : IM_COL32(255, 255, 255, 255));
        else
            dl->AddRectFilled(p0, ImVec2(p0.x + size, p0.y + size), IM_COL32(30, 22, 15, 255));
    }

    void CloseList()
    {
        g_listOpen = false;
        SettingsMenu::BlockUntilRelease();
        XamNotifyEnqueueEvent(9, 0); // system UI closed
        LOGFN("[ach] achievement list closed");
    }

    void HandleListInput(double now, int visible)
    {
        XAMINPUT_GAMEPAD pad;
        hid::GetRawPad(pad);
        uint16_t b = pad.wButtons;
        if (pad.sThumbLY > 16000) b |= XAMINPUT_GAMEPAD_DPAD_UP;
        if (pad.sThumbLY < -16000) b |= XAMINPUT_GAMEPAD_DPAD_DOWN;
        if (g_listJustOpened)
        {
            g_prevButtons = b;
            g_listJustOpened = false;
            g_heldDir = 0;
            return;
        }
        const uint16_t pressed = b & ~g_prevButtons;
        g_prevButtons = b;
        if (pressed & (XAMINPUT_GAMEPAD_B | XAMINPUT_GAMEPAD_START | XAMINPUT_GAMEPAD_BACK | XAMINPUT_GAMEPAD_A))
        {
            CloseList();
            return;
        }
        int dir = (b & XAMINPUT_GAMEPAD_DPAD_UP) ? -1 : (b & XAMINPUT_GAMEPAD_DPAD_DOWN) ? 1 : 0;
        bool fire = false;
        if (dir != g_heldDir) { g_heldDir = dir; if (dir) { fire = true; g_repeatAt = now + 0.4; } }
        else if (dir && now >= g_repeatAt) { fire = true; g_repeatAt = now + 0.11; }
        if (fire && !g_list.empty())
            g_selected = std::clamp(g_selected + dir, 0, int(g_list.size()) - 1);
        (void)visible;
    }
}

void Achievements::Unlock(uint32_t id, const char* source)
{
    std::lock_guard lock(g_mutex);
    LoadLocked();
    const Info* info = Find(id);
    if (g_unlocked.count(id))
    {
        LOGFN("[ach] achievement {} ({}) already unlocked ({})", id, info ? info->name : "?", source);
        return;
    }
    g_unlocked[id] = int64_t(std::time(nullptr));
    SaveLocked();
    g_toasts.push_back({ id, -1.0 });
    LOGFN("[ach] ACHIEVEMENT UNLOCKED {}: \"{}\" - {} ({} points, {})", id, info ? info->name : "?", info ? info->description : "", info ? info->points : 0, source);
}

void Achievements::OpenList()
{
    {
        std::lock_guard lock(g_mutex);
        LoadLocked();
        g_listJustOpened = true;
        g_listOpenTime = -1;
    }
    XamNotifyEnqueueEvent(9, 1); // system UI opened
    g_listOpen = true;
    LOGFN("[ach] achievement list opened ({} of {} unlocked)", g_unlocked.size(), g_list.size());
}

bool Achievements::IsListOpen()
{
    return g_listOpen;
}

bool Achievements::WantsDraw()
{
    std::lock_guard lock(g_mutex);
    return g_listOpen || !g_toasts.empty();
}

int Achievements::IconCount()
{
    std::lock_guard lock(g_mutex);
    if (g_xex.imageBase == 0)
        return 0;
    LoadLocked();
    return int(g_list.size());
}

bool Achievements::IconPixels(int index, int& w, int& h, std::vector<uint8_t>& rgba)
{
    std::lock_guard lock(g_mutex);
    LoadLocked();
    if (index < 0 || index >= int(g_list.size()) || g_list[index].png.empty())
        return false;
    int n = 0;
    uint8_t* p = stbi_load_from_memory(g_list[index].png.data(), int(g_list[index].png.size()), &w, &h, &n, 4);
    if (!p)
        return false;
    rgba.assign(p, p + size_t(w) * h * 4);
    stbi_image_free(p);
    return true;
}

void Achievements::Draw(ImDrawList* dl, float W, float H, float u, double now)
{
    std::lock_guard lock(g_mutex);
    ImFont* body = UiStyle::Body();
    ImFont* smallFont = UiStyle::Small();
    ImFont* large = UiStyle::Large();

    // ---- list ----
    if (g_listOpen)
    {
        if (g_listOpenTime < 0) g_listOpenTime = now;
        const int n = int(g_list.size());
        const float rowH = 46 * u;
        const float panelW = 980 * u;
        const int visible = std::min(n, int((H - 230 * u) / rowH));
        const float panelH = 150 * u + rowH * std::max(visible, 1) + 60 * u;
        const float px = (W - panelW) * 0.5f, py = std::max(4 * u, (H - panelH) * 0.5f);

        if (!SettingsMenu::IsOpen())
        {
            HandleListInput(now, visible);
            auto mouse = KbmInput::TakeOverlayMouse();
            if (mouse.rightClicks)
                CloseList();
            if (g_listOpen && mouse.wheel != 0 && n)
                g_selected = std::clamp(g_selected - int(mouse.wheel), 0, n - 1);
            if (g_listOpen && mouse.x >= 0 && (mouse.moved || mouse.leftClicks))
            {
                const float mx = mouse.x * W / 1280.0f, my = mouse.y * H / 720.0f;
                const float ry0 = py + 130 * u;
                if (mx >= px && mx <= px + panelW && my >= ry0 && my < ry0 + visible * rowH)
                    g_selected = std::clamp(g_scroll + int((my - ry0) / rowH), 0, n - 1);
                else if (mouse.leftClicks && (mx < px || mx > px + panelW || my < py || my > py + panelH))
                    CloseList();
            }
        }
        if (g_listOpen)
        {
            if (g_selected < g_scroll) g_scroll = g_selected;
            if (g_selected >= g_scroll + visible) g_scroll = g_selected - visible + 1;
            const float anim = float(std::clamp((now - g_listOpenTime) / 0.15, 0.0, 1.0));
            dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(0, 0, 0, int(160 * anim)));
            UiStyle::Panel(dl, ImVec2(px, py), ImVec2(px + panelW, py + panelH), u);
            const char* title = "Achievements";
            const float ts = large->FontSize;
            ImVec2 sz = large->CalcTextSizeA(ts, FLT_MAX, 0, title);
            UiStyle::TextShadow(dl, large, ts, ImVec2(px + (panelW - sz.x) * 0.5f, py + 14 * u), UiStyle::Title, title, u);
            uint32_t got = 0, total = 0;
            for (auto& i : g_list) { total += i.points; if (g_unlocked.count(i.id)) got += i.points; }
            const std::string sum = fmt::format("{} of {} unlocked     {} / {} points     Profile: Player", g_unlocked.size(), n, got, total);
            ImVec2 ss = smallFont->CalcTextSizeA(smallFont->FontSize, FLT_MAX, 0, sum.c_str());
            dl->AddText(smallFont, smallFont->FontSize, ImVec2(px + (panelW - ss.x) * 0.5f, py + 70 * u), UiStyle::Help, sum.c_str());
            const float ly = py + 112 * u;
            dl->AddLine(ImVec2(px + 40 * u, ly), ImVec2(px + panelW - 40 * u, ly), UiStyle::GoldDark, 1.5f * u);
            UiStyle::Gem(dl, ImVec2(px + panelW * 0.5f, ly), 6 * u, UiStyle::Gold);

            const float rx0 = px + 30 * u, rx1 = px + panelW - 30 * u;
            for (int r = 0; r < visible; r++)
            {
                const int i = g_scroll + r;
                if (i >= n) break;
                const Info& a = g_list[i];
                const float y0 = py + 130 * u + r * rowH, y1 = y0 + rowH - 4 * u;
                const auto it = g_unlocked.find(a.id);
                const bool unlocked = it != g_unlocked.end();
                if (i == g_selected)
                    UiStyle::Highlight(dl, ImVec2(rx0, y0), ImVec2(rx1, y1), u);
                Icon(dl, i, !unlocked, ImVec2(rx0 + 8 * u, y0 + 3 * u), rowH - 10 * u, u);
                const float tx = rx0 + rowH + 14 * u;
                UiStyle::TextShadow(dl, body, body->FontSize * 0.9f, ImVec2(tx, y0 + 1 * u), unlocked ? UiStyle::Value : UiStyle::Text, a.name.c_str(), u);
                dl->AddText(smallFont, smallFont->FontSize * 0.85f, ImVec2(tx + 330 * u, y0 + 8 * u), unlocked ? UiStyle::Help : UiStyle::TextDim, a.description.c_str());
                std::string state;
                if (unlocked)
                {
                    std::time_t t = std::time_t(it->second);
                    std::tm tm{};
#ifdef _WIN32
                    localtime_s(&tm, &t);
#else
                    localtime_r(&t, &tm);
#endif
                    char buf[32];
                    std::strftime(buf, sizeof(buf), "%d %b %Y", &tm);
                    state = fmt::format("{}  -  {} pts", buf, a.points);
                }
                else
                {
                    state = fmt::format("Locked  -  {} pts", a.points);
                }
                ImVec2 st = smallFont->CalcTextSizeA(smallFont->FontSize * 0.85f, FLT_MAX, 0, state.c_str());
                dl->AddText(smallFont, smallFont->FontSize * 0.85f, ImVec2(rx1 - st.x - 14 * u, y0 + 8 * u), unlocked ? UiStyle::Status : UiStyle::TextDim, state.c_str());
            }
            if (n == 0)
                dl->AddText(body, body->FontSize, ImVec2(px + 60 * u, py + 140 * u), UiStyle::TextDim, "No achievement data found in default.xex");
            float x = px + panelW - 40 * u;
            const float hy = py + panelH - 30 * u;
            UiStyle::Hint(dl, x, hy, 1, "Esc", "Close", u);
            const char* keys = Config::KeyboardMouse ? "Up / Down or mouse wheel to scroll    Unlocks are saved in the user folder"
                                             : "Up / Down to scroll    Unlocks are saved in the user folder"; // Step 15
            dl->AddText(smallFont, smallFont->FontSize * 0.85f, ImVec2(px + 44 * u, hy - smallFont->FontSize * 0.45f), UiStyle::TextDim, keys);
        }
    }

    // ---- toast (newest unlock, one at a time) ----
    while (!g_toasts.empty())
    {
        Toast& t = g_toasts.front();
        if (t.start < 0) t.start = now;
        const double age = now - t.start;
        const double life = 6.0;
        if (age > life) { g_toasts.pop_front(); continue; }
        const int index = IndexOf(t.id);
        const Info* a = index >= 0 ? &g_list[index] : nullptr;
        const float slide = float(std::min(std::clamp(age / 0.35, 0.0, 1.0), std::clamp((life - age) / 0.4, 0.0, 1.0)));
        const float e = 1.0f - (1.0f - slide) * (1.0f - slide);
        const float tw = 600 * u, th = 104 * u;
        const float x0 = (W - tw) * 0.5f;
        // slides in from the top; from the bottom while the achievement list covers the top
        const float y0 = g_listOpen ? H - (th + 30 * u) * e : -th + (th + 30 * u) * e;
        UiStyle::Panel(dl, ImVec2(x0, y0), ImVec2(x0 + tw, y0 + th), u);
        const float isz = th - 28 * u;
        Icon(dl, index, false, ImVec2(x0 + 16 * u, y0 + 14 * u), isz, u);
        const float tx = x0 + 32 * u + isz;
        dl->AddText(smallFont, smallFont->FontSize, ImVec2(tx, y0 + 12 * u), UiStyle::Status, "Achievement Unlocked");
        UiStyle::TextShadow(dl, body, body->FontSize, ImVec2(tx, y0 + 36 * u), UiStyle::Value, a ? a->name.c_str() : fmt::format("Achievement {}", t.id).c_str(), u);
        if (a)
        {
            dl->AddText(smallFont, smallFont->FontSize * 0.9f, ImVec2(tx, y0 + 68 * u), UiStyle::Help, a->description.c_str());
            const std::string pts = fmt::format("{} pts", a->points);
            ImVec2 ps = body->CalcTextSizeA(body->FontSize, FLT_MAX, 0, pts.c_str());
            UiStyle::TextShadow(dl, body, body->FontSize, ImVec2(x0 + tw - ps.x - 22 * u, y0 + 12 * u), UiStyle::Title, pts.c_str(), u);
        }
        break;
    }
}
