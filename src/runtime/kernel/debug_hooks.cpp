#include <stdafx.h>
#include <kernel/function.h>
#include <os/logger.h>
#include <gpu/font_scale.h>
#include <hid/mouse_pick.h>
#include <hid/input_script.h>

// Debug wrappers around single guest functions (the recompiled functions are weak aliases
// of __imp__sub_XXXXXXXX, so a strong sub_XXXXXXXX here replaces every call to them).
// Only for investigations; each wrapper logs a limited number of calls.

extern "C" PPC_FUNC(__imp__sub_82524F00);

// FreeType FT_Load_Glyph(face, glyph_index, load_flags) as used by the font glyph cache.
PPC_FUNC(sub_82524F00)
{
    static std::atomic<int> s_count;
    const uint32_t face = ctx.r3.u32, index = ctx.r4.u32, flags = ctx.r5.u32;
    __imp__sub_82524F00(ctx, base);
    if (ctx.r3.u32 == 0)
        FontScale::OnGlyphLoaded(base, face, index, flags); // Step 9a: sharp text at high resolutions
    static const bool enabled = getenv("TL_DEBUG_FT") != nullptr; // set TL_DEBUG_FT=1 to trace
    if (!enabled)
        return;
    static std::mutex s_m;
    static std::map<uint32_t, int> s_perFlags;
    int perFlags;
    {
        std::lock_guard l(s_m);
        perFlags = s_perFlags[flags]++;
    }
    const int n = s_count++;
    if (n % 1000 == 999)
        LOGFN("[ft] {} FT_Load_Glyph calls", n + 1);
    if (perFlags < 5 || (ctx.r3.u32 != 0 && n < 400))
        LOGFN("[ft] FT_Load_Glyph(face 0x{:08X}, glyph {}, flags 0x{:X}) -> {}", face, index, flags, ctx.r3.s32);

    // Dump the rendered bitmap of a few glyphs (FT 2.3 layouts: face->glyph at +84;
    // slot: metrics +24, format +72, bitmap {rows,width,pitch,buffer,num_grays,pixel_mode} +76, outline +108).
    if ((flags & 4) && perFlags >= 20 && perFlags < 23 && ctx.r3.u32 == 0)
    {
        auto u32 = [&](uint32_t a) { return uint32_t(*(be<uint32_t>*)(base + a)); };
        uint32_t slot = u32(face + 84);
        uint32_t rows = u32(slot + 76), width = u32(slot + 80), buffer = u32(slot + 88);
        int32_t pitch = int32_t(u32(slot + 84));
        uint8_t mode = base[slot + 94];
        int16_t nPoints = int16_t(uint16_t(*(be<uint16_t>*)(base + slot + 110)));
        uint32_t points = u32(slot + 112);
        uint32_t size = u32(face + 88);
        if (size)
            LOGFN("[ft]  face units_per_EM {} size: ppem {}x{} scale 0x{:08X} 0x{:08X} asc {} desc {} height {}", uint16_t(*(be<uint16_t>*)(base + face + 68)),
                uint16_t(*(be<uint16_t>*)(base + size + 12)), uint16_t(*(be<uint16_t>*)(base + size + 14)), u32(size + 16), u32(size + 20),
                int32_t(u32(size + 24)), int32_t(u32(size + 28)), int32_t(u32(size + 32)));
        LOGFN("[ft]  slot 0x{:08X} metrics w {} h {} format 0x{:08X} bitmap {}x{} pitch {} mode {} buffer 0x{:08X} outline points {} first ({}, {}) ({}, {})",
            slot, int32_t(u32(slot + 24)), int32_t(u32(slot + 28)), u32(slot + 72), width, rows, pitch, mode, buffer, nPoints,
            points ? int32_t(u32(points)) : 0, points ? int32_t(u32(points + 4)) : 0, points ? int32_t(u32(points + 8)) : 0, points ? int32_t(u32(points + 12)) : 0);
        if (buffer && rows < 64 && width < 80)
        {
            for (uint32_t y = 0; y < rows; y++)
            {
                std::string line;
                for (uint32_t x = 0; x < width; x++)
                {
                    uint8_t v = base[buffer + y * pitch + x];
                    line += v == 0 ? '.' : v < 64 ? '-' : v < 160 ? '+' : '#';
                }
                LOGFN("[ft]   {}", line);
            }
        }
    }
}

// Step 10 (playthrough tests): the game's own developer console.
// The XBLA build still contains Torchlight's console (CConsole, commands HELP, LEVELUP, GOD, ASCEND, DESCEND,
// TOWN, MONEY, STATPOINTS, SKILLPOINTS, QUESTCOMPLETE, IDALL, KILLALL, ...; parser sub_8234BE20). On the console
// it was opened through the system keyboard; here the test pipe/script command "console <text>" queues a line,
// and it runs at the end of the game's per-frame update sub_821A83C8(game, dt) on the main thread:
// console = *(game + 5312), std::wstring built with the guest's own constructor sub_821AC490, then the guest's
// command entry sub_8234A900(console, std::wstring by value; it splits on ';' and destroys the string).
// The command text and results are not printed by the XBLA build, so we only log the line.
namespace DevConsole
{
    static std::mutex s_mutex;
    static std::vector<std::string> s_queue;
    void Queue(const std::string& text)
    {
        std::lock_guard l(s_mutex);
        s_queue.push_back(text);
    }
}

// Step 16: skip the "Begin" box (Xbox "which controller is player 1" screen). The main menu's update
// (sub_8238C3A8, r3 = menu) keeps its PressAScreen window at +304 (layout main_xenon "PressAScreen");
// while it is shown, XamInputGetState reports Cross on pad 0 for a moment (AutoBeginPressed), which
// is what the player would press. The menu then shows the full list (Continue / Load Character).
namespace AutoBegin
{
    std::atomic<double> g_pressUntil{ 0 };
    double g_visibleSince = -1, g_lastPress = -10;
}

bool AutoBeginPressed()
{
    return InputScript::Now() < AutoBegin::g_pressUntil.load();
}

// Step 20: the loading screen's hourglass (layout loading "HOURGLASS", window at this+868) pulses with
// alpha = sin(t) * 0.5 + 0.5 where t (float at this+880) grows by 1.0 every *frame* (sub_82337D58).
// That is a 6-frame cycle: on the console loading frames were rare, here it flickers. the author: it should just
// stay put - keep t so the next frame's sin(t + 1) is 1 (fully visible, no pulsing).
extern "C" PPC_FUNC(__imp__sub_82337D58);
PPC_FUNC(sub_82337D58)
{
    const uint32_t self = ctx.r3.u32;
    const float t = 1.5707963f - 1.0f;
    uint32_t bits;
    memcpy(&bits, &t, 4);
    PPC_STORE_U32(self + 880, bits);
    __imp__sub_82337D58(ctx, base);
}

// Step 17: black screen at startup until the title menu has settled (the author: the hero "flinches" when the
// title first appears): fully black until 1 s after the menu's first update, then a 0.3 s fade-in.
// Never longer than 10 s (no title menu seen = no cover).
static std::atomic<double> g_menuFirstSeen{ -1 };
static std::atomic<double> g_titleMenuLast{ -10 };

// Step 17c: the first GUI sheet is set when the startup logo (ESRB rating) appears: logo start time.
static std::atomic<double> g_logoStart{ -1 };
void StartupOnGuiSheet(uint32_t sheet)
{
    if (g_logoStart.load() < 0)
        g_logoStart = InputScript::Now();
}

// Step 17c: the title menu is created by sub_8238BEE8 (it looks up "PressAScreen" etc.), before its
// first frame is drawn. Here (still on the logo) the guest main thread waits until the logo has been up
// for 3 s (as on the console, where the slower load kept it up that long), and the black cover starts
// now - before the menu's first frame, so there is no flash of the menu before the fade-in.
extern "C" PPC_FUNC(__imp__sub_8238BEE8);
PPC_FUNC(sub_8238BEE8)
{
    if (g_menuFirstSeen.load() < 0)
    {
        const double logo = g_logoStart.load();
        if (logo >= 0)
        {
            const double wait = logo + 3.0 - InputScript::Now();
            if (wait > 0 && wait < 3.0)
            {
                LOGFN("[ui] startup logo held {:.2f} s more (3 s in total)", wait);
                std::this_thread::sleep_for(std::chrono::duration<double>(wait));
            }
        }
        g_menuFirstSeen = InputScript::Now();
    }
    __imp__sub_8238BEE8(ctx, base);
}
// Step 18: "Recomp by r/evillurkz" at the bottom right of the title screen (ui/settings_menu.cpp)
bool TitleMenuOnScreen()
{
    return InputScript::Now() - g_titleMenuLast.load() < 0.25;
}

float StartupCoverAlpha()
{
    const double now = InputScript::Now();
    const double seen = g_menuFirstSeen.load();
    if (seen < 0)
        return 0.0f; // Step 17b: the startup logo shows as before; black only from the title menu's start
    const double t = now - (seen + 1.0);
    return t <= 0 ? 1.0f : t >= 0.3 ? 0.0f : float(1.0 - t / 0.3);
}

extern "C" PPC_FUNC(__imp__sub_8238C3A8);
PPC_FUNC(sub_8238C3A8)
{
    const uint32_t menu = ctx.r3.u32;
    const uint32_t win = PPC_LOAD_U32(menu + 304);
    const double now = InputScript::Now();
    {
        // Step 18: title menu on screen (its root window at +12 visible) - for the credit line
        const uint32_t root = PPC_LOAD_U32(menu + 12);
        if (root >= 0x40000000 && root < 0x50000000 && base[root + 353] != 0)
            g_titleMenuLast = now;
    }
    if (g_menuFirstSeen.load() < 0)
        g_menuFirstSeen = now; // Step 17 (normally already set when the menu was created, see above)
    // Step 16b: bypass it completely: the menu shows PressAScreen only while the active user (global
    // 0x83068CC4) is not in the signed-in mask (0x83559530). Make pad 0 / profile 0 the active user before
    // the menu's first look, so the box never appears.
    {
        constexpr uint32_t kActiveUser = 0x83068CC4, kPressPad = 0x83068CC8, kSignedInMask = 0x83559530;
        const uint32_t user = PPC_LOAD_U32(kActiveUser), mask = PPC_LOAD_U32(kSignedInMask);
        if ((mask & 1) && (user > 3 || !(mask & (1u << user))))
        {
            PPC_STORE_U32(kActiveUser, 0);
            PPC_STORE_U32(kPressPad, 0);
            LOGFN("[ui] Begin screen bypassed (player 1 = pad 0; was user {:08X}, signed-in mask {:08X})", user, mask);
        }
    }
    // CEGUI 0.6 Window: byte +353 = visible
    const bool shown = win >= 0x40000000 && win < 0x50000000 && base[win + 353] != 0;
    if (!shown)
        AutoBegin::g_visibleSince = -1;
    else
    {
        if (AutoBegin::g_visibleSince < 0)
            AutoBegin::g_visibleSince = now;
        if (now - AutoBegin::g_visibleSince > 0.3 && now - AutoBegin::g_lastPress > 1.0)
        {
            AutoBegin::g_lastPress = now;
            AutoBegin::g_pressUntil = now + 0.12;
            LOGFN("[ui] Begin screen skipped (Cross on pad 0)");
        }
    }
    __imp__sub_8238C3A8(ctx, base);
}

extern "C" PPC_FUNC(__imp__sub_821A83C8);
PPC_FUNC(sub_821A83C8)
{
    const uint32_t game = ctx.r3.u32;
    __imp__sub_821A83C8(ctx, base);
    {
        PPCContext saved = ctx;
        MousePick::Update(ctx, base, game); // Step 10: mouse picking (hid/mouse_pick.cpp)
        ctx = saved;
    }

    std::vector<std::string> cmds;
    {
        std::lock_guard l(DevConsole::s_mutex);
        cmds.swap(DevConsole::s_queue);
    }
    if (cmds.empty())
        return;
    const uint32_t console = PPC_LOAD_U32(game + 5312);
    for (const auto& cmd : cmds)
    {
        if (console == 0)
        {
            LOGFN_WARNING("[console] no console object (game 0x{:08X}), dropped: {}", game, cmd);
            continue;
        }
        PPCContext saved = ctx;
        const uint32_t savedR1 = ctx.r1.u32;
        ctx.r1.u64 = (savedR1 - 0x600) & ~0xFull;
        PPC_STORE_U32(ctx.r1.u32, savedR1);           // back chain
        const uint32_t str = ctx.r1.u32 + 0x100;      // std::wstring object (24 bytes)
        const uint32_t text = ctx.r1.u32 + 0x200;     // wide text, max 511 chars
        size_t n = std::min<size_t>(cmd.size(), 511);
        for (size_t i = 0; i < n; i++)
            PPC_STORE_U16(text + uint32_t(i) * 2, uint16_t((unsigned char)cmd[i]));
        PPC_STORE_U16(text + uint32_t(n) * 2, 0);
        ctx.r3.u64 = str;
        ctx.r4.u64 = text;
        sub_821AC490(ctx, base);                      // std::wstring(const wchar_t*)
        ctx.r3.u64 = console;
        ctx.r4.u64 = str;
        sub_8234A900(ctx, base);                      // run (and destroy the string)
        LOGFN("[console] ran: {}", cmd);
        ctx = saved;
    }
}
