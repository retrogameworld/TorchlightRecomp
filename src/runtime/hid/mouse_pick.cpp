// Step 10 - real mouse picking for the PC controls. See mouse_pick.h.
//
// Everything below was found in the recompiled code / guest memory of this XEX (title update v1.15):
//
// World (gameplay):
//  * Every unit (player, monsters, NPCs, pets, items, ...) is built by the CBaseUnit constructor
//    sub_8227FB98(this) and destroyed by sub_8227FDB8(this); both are wrapped to keep a set of live units.
//    The class is read from the first word (vtable): CMonster 0x820055AC (monsters, NPCs, pets), CPlayer 0x820053C4.
//  * CBaseUnit/CCharacter fields: +436/+440/+444 = current world position (x, y up, z); CCharacter +892 =
//    current health (float, 0 = dead), +896 = max health; CMonster +1444 = owner (the player for pets and
//    summons). No field that tells NPCs from monsters was found (guest memory diffs), so the first press on
//    a target is Cross: an NPC opens its dialog (menu mode); if nothing opened 0.3 s later it is a monster
//    and gets Square (Cross does not attack in this game).
//  * Developer console object = *(game + 5312) (game = r3 of the per-frame update sub_821A83C8),
//    console + 48 = CGameClient; client + 44 = the player, client + 16 = CCameraControl, + 8 = the Ogre
//    camera (OctreeCamera, vtable 0x82005994): +508 projection matrix (4x4 row-major, GL style),
//    +572 view matrix (4x4 row-major). Projection gives the game's 1280x720 UI space like the mouse.
//  * Square (X) is the basic attack (it hits what is in front of the hero), Cross (A) talks / interacts
//    (tested: Cross next to a monster does nothing).
//
// Menus:
//  * The game's pad navigation is a "TabNavigation" object per menu (init sub_82346D10 / sub_82346F98 /
//    sub_823471C8, r3 = this): +0/+4 = std::vector<CEGUI::Window*> of the focusable buttons, +16 = pointer
//    to the focused element, +144 = navigation disabled. Its CEGUI GamepadButtonDown handler is
//    sub_82347798(this, args). Focus change (same as the game's own D-pad code in sub_82347870):
//    *(+16) = &vec[i]; sub_825AE9E0(old window); sub_825AE920(new window); sub_82348508(new window).
//  * CEGUI 0.6 Window: +80 parent, byte +352 enabled, byte +353 visible, +648 cached screen rect
//    {top, bottom, left, right} in 1280x720 UI pixels (valid byte +664).
#include <stdafx.h>
#include "mouse_pick.h"
#include <kernel/function.h>
#include <hid/kbm_input.h>
#include <user/config.h>
#include <hid/input_script.h>
#include <os/logger.h>

uint32_t MousePickActiveSheet(uint8_t* base);
void MousePickFindMenuOfFocus(uint8_t* base);
void StartupOnGuiSheet(uint32_t sheet); // kernel/debug_hooks.cpp

namespace
{
    constexpr uint32_t kVtMonster = 0x820055AC;
    constexpr uint32_t kVtPlayer = 0x820053C4;
    constexpr uint32_t kVtOgreCamera = 0x82005994;

    std::mutex g_unitMutex;
    std::unordered_set<uint32_t> g_units;
    std::mutex g_navMutex;
    std::vector<uint32_t> g_navs;     // TabNavigation objects (newest last)
    std::atomic<uint32_t> g_lastNav{ 0 };

    std::atomic<double> g_lastUpdate{ -100.0 };
    std::atomic<bool> g_hasTarget{ false };

    // gameplay target
    uint32_t g_target = 0;
    bool g_targetHostile = false;  // known to be a monster (Cross on it opened nothing)
    double g_probeTime = 0;        // Cross sent at this time to find out (0 = not yet)
    bool g_targetHeld = false;     // the press that picked it is still held
    bool g_targetDone = false;     // single click: one attack / interaction done
    uint32_t g_lastPressSerial = 0, g_lastMenuClick = 0, g_lastMove = 0;

    // Step 12: D-pad walk to a clicked item of a self-managed menu, then Cross
    uint32_t g_seekCandidateNav = 0, g_seekCandidateWin = 0;
    uint32_t g_seekNav = 0, g_seekWin = 0;
    int g_seekSteps = 0;
    double g_seekNext = 0;
    double g_nextAction = 0;
    double g_targetSince = 0;
    double g_lastHoldPick = 0;

    // ground click (no monster under the cursor): walk exactly to the clicked spot, then Cross once
    // (picks up the item there, opens the chest, takes the stairs / door - PC Torchlight behaviour)
    bool g_groundPending = false;  // pressed on the ground, waiting for the release
    double g_groundPressTime = 0;
    float g_groundX = 0, g_groundZ = 0;
    bool g_groundWalk = false;
    double g_groundSince = 0, g_groundProgressTime = 0;
    float g_groundBest = 1e9f;

    struct Vec3 { float x, y, z; };

    inline uint8_t* B(uint8_t* base, uint32_t a) { return base + a; }
    inline bool Ptr(uint32_t a) { return a >= 0x40000000 && a < 0x50000000 || a >= 0xA0000000 && a < 0xA8000000; }

    bool ReadCamera(uint8_t* base, uint32_t cam, float view[16], float proj[16])
    {
        if (!Ptr(cam) || PPC_LOAD_U32(cam) != kVtOgreCamera)
            return false;
        for (int i = 0; i < 16; i++)
        {
            uint32_t v = PPC_LOAD_U32(cam + 572 + i * 4), p = PPC_LOAD_U32(cam + 508 + i * 4);
            memcpy(&view[i], &v, 4);
            memcpy(&proj[i], &p, 4);
        }
        return proj[15] == 0.0f && proj[14] < -0.5f && view[15] == 1.0f;
    }

    Vec3 Pos(uint8_t* base, uint32_t u)
    {
        Vec3 p;
        uint32_t x = PPC_LOAD_U32(u + 436), y = PPC_LOAD_U32(u + 440), z = PPC_LOAD_U32(u + 444);
        memcpy(&p.x, &x, 4); memcpy(&p.y, &y, 4); memcpy(&p.z, &z, 4);
        return p;
    }

    float F(uint8_t* base, uint32_t a) { uint32_t v = PPC_LOAD_U32(a); float f; memcpy(&f, &v, 4); return f; }

    // Step 12: character +640 = team (0 = neutral: town NPCs, stash, also breakable barrels / crates;
    // 1 = the hero's side: pet, summons; 2 = monsters). Found by comparing town NPCs, monsters and the pet.
    constexpr uint32_t kTeamHero = 1, kTeamMonster = 2;
    uint32_t Team(uint8_t* base, uint32_t u) { return PPC_LOAD_U32(u + 640); }

    // world -> 1280x720 UI pixels; false if behind the camera
    bool Project(const float* V, const float* P, Vec3 w, float& sx, float& sy)
    {
        float v[4];
        for (int r = 0; r < 4; r++) v[r] = V[r * 4] * w.x + V[r * 4 + 1] * w.y + V[r * 4 + 2] * w.z + V[r * 4 + 3];
        float c[4];
        for (int r = 0; r < 4; r++) c[r] = P[r * 4] * v[0] + P[r * 4 + 1] * v[1] + P[r * 4 + 2] * v[2] + P[r * 4 + 3] * v[3];
        if (c[3] <= 0.01f) return false;
        sx = (c[0] / c[3] + 1.0f) * 0.5f * 1280.0f;
        sy = (1.0f - c[1] / c[3]) * 0.5f * 720.0f;
        return true;
    }

    struct World { uint32_t player = 0; float V[16], P[16]; };

    // Step 12f: camera / hero facing snapshot for MousePick::AimTurnTime (keyboard thread)
    struct AimState { bool valid = false; World w{}; Vec3 pos{}; float fx = 0, fz = 0; double time = 0; };
    std::mutex g_aimMutex;
    AimState g_aim;

    bool GetWorld(uint8_t* base, uint32_t game, World& w)
    {
        if (!Ptr(game)) return false;
        const uint32_t console = PPC_LOAD_U32(game + 5312);
        if (!Ptr(console)) return false;
        const uint32_t client = PPC_LOAD_U32(console + 48);
        if (!Ptr(client)) return false;
        w.player = PPC_LOAD_U32(client + 44);
        if (!Ptr(w.player) || PPC_LOAD_U32(w.player) != kVtPlayer) return false;
        const uint32_t camCtl = PPC_LOAD_U32(client + 16);
        if (!Ptr(camCtl)) return false;
        return ReadCamera(base, PPC_LOAD_U32(camCtl + 8), w.V, w.P);
    }

    bool Alive(uint8_t* base, uint32_t u)
    {
        if (!Ptr(u) || PPC_LOAD_U32(u) != kVtMonster) return false;
        {
            std::lock_guard l(g_unitMutex);
            if (!g_units.count(u)) return false;
        }
        return F(base, u + 892) > 0.0f;
    }

    // The monster / NPC under the cursor (closest to it), 0 if none.
    uint32_t PickMonster(uint8_t* base, const World& w, float mx, float my, float slack = 0.0f)
    {
        std::vector<uint32_t> units;
        {
            std::lock_guard l(g_unitMutex);
            units.assign(g_units.begin(), g_units.end());
        }
        uint32_t best = 0;
        float bestScore = 1e9f;
        for (uint32_t u : units)
        {
            if (!Ptr(u) || PPC_LOAD_U32(u) != kVtMonster) continue;
            if (PPC_LOAD_U32(u + 1444) == w.player) continue; // own pet / summons
            if (Team(base, u) == kTeamHero) continue;
            if (F(base, u + 892) <= 0.0f) continue;           // dead
            Vec3 feet = Pos(base, u), head = feet;
            head.y += 1.8f;
            float fx, fy, hx, hy;
            if (!Project(w.V, w.P, feet, fx, fy) || !Project(w.V, w.P, head, hx, hy)) continue;
            const float height = std::max(20.0f, fy - hy);
            const float halfW = std::max(18.0f, height * 0.45f);
            const float cx = (fx + hx) * 0.5f;
            if (mx < cx - halfW - slack || mx > cx + halfW + slack || my < hy - height * 0.35f - slack || my > fy + height * 0.2f + slack) continue;
            const float dx = mx - cx, dy = my - (fy + hy) * 0.5f;
            const float score = dx * dx + dy * dy;
            if (score < bestScore) { bestScore = score; best = u; }
        }
        return best;
    }

    // World direction -> left stick (camera relative: stick up = away from the camera on the ground).
    void WorldToStick(const World& w, float dx, float dz, float& sx, float& sy)
    {
        // camera right = view row 0, camera back = view row 2 (both projected on the ground plane)
        float rx = w.V[0], rz = w.V[2];
        float fx = -w.V[8], fz = -w.V[10];
        float rl = std::sqrt(rx * rx + rz * rz), fl = std::sqrt(fx * fx + fz * fz);
        if (rl < 1e-4f || fl < 1e-4f) { sx = sy = 0; return; }
        rx /= rl; rz /= rl; fx /= fl; fz /= fl;
        sx = dx * rx + dz * rz;
        sy = dx * fx + dz * fz;
        const float l = std::sqrt(sx * sx + sy * sy);
        if (l > 1e-4f) { sx /= l; sy /= l; }
    }

    // 1280x720 cursor -> point on the ground plane y = planeY
    bool Unproject(const World& w, float mx, float my, float planeY, float& gx, float& gz)
    {
        const float nx = mx / 640.0f - 1.0f, ny = 1.0f - my / 360.0f;
        if (std::abs(w.P[0]) < 1e-6f || std::abs(w.P[5]) < 1e-6f) return false;
        const float dv[3] = { nx / w.P[0], ny / w.P[5], -1.0f };
        // V = [R | t]: world dir = R^T dv, camera position = -R^T t
        float d[3], c[3];
        for (int i = 0; i < 3; i++)
        {
            d[i] = w.V[0 * 4 + i] * dv[0] + w.V[1 * 4 + i] * dv[1] + w.V[2 * 4 + i] * dv[2];
            c[i] = -(w.V[0 * 4 + i] * w.V[3] + w.V[1 * 4 + i] * w.V[7] + w.V[2 * 4 + i] * w.V[11]);
        }
        if (std::abs(d[1]) < 1e-5f) return false;
        const float t = (planeY - c[1]) / d[1];
        if (t <= 0) return false;
        gx = c[0] + d[0] * t;
        gz = c[2] + d[2] * t;
        return true;
    }

    // ---------------------------------------------------------------------------------------------
    // Menus
    bool WindowVisible(uint8_t* base, uint32_t win)
    {
        // Step 12: also under the GUI sheet that is shown (0 = not known yet: no check)
        const uint32_t sheet = MousePickActiveSheet(base);
        for (int depth = 0; win != 0 && depth < 32; depth++)
        {
            if (!Ptr(win)) return false;
            if (base[win + 353] == 0) return false;
            if (win == sheet) return true;
            const uint32_t parent = PPC_LOAD_U32(win + 80);
            if (parent == 0 && sheet != 0) return false; // root of a sheet that is not shown
            win = parent;
        }
        return true;
    }

    bool WindowRect(uint8_t* base, uint32_t win, float& l, float& t, float& r, float& b)
    {
        if (base[win + 664] == 0) return false;
        t = F(base, win + 648); b = F(base, win + 652); l = F(base, win + 656); r = F(base, win + 660);
        return r > l + 2 && b > t + 2 && r < 4000 && b < 4000;
    }

    bool NavValid(uint8_t* base, uint32_t nav, uint32_t& begin, uint32_t& end, uint32_t& cur)
    {
        if (!Ptr(nav)) return false;
        begin = PPC_LOAD_U32(nav); end = PPC_LOAD_U32(nav + 4); cur = PPC_LOAD_U32(nav + 16);
        if (!Ptr(begin) || end < begin || end - begin > 4 * 256 || ((end - begin) & 3)) return false;
        if (cur < begin || cur >= end || ((cur - begin) & 3)) return false;
        // +144 = the TabNavigation's own pad handling is off. Some screens (character creation) move the
        // focus themselves then, still through +16; with the shown sheet known, those menus are usable.
        if (base[nav + 144] != 0 && MousePickActiveSheet(base) == 0) return false;
        return true;
    }

    void CallGuest(PPCContext& ctx, uint8_t* base, void (*fn)(PPCContext&, uint8_t*), uint32_t r3)
    {
        PPCContext saved = ctx;
        const uint32_t sp = ctx.r1.u32;
        ctx.r1.u64 = (sp - 0x200) & ~0xFull;
        PPC_STORE_U32(ctx.r1.u32, sp);
        ctx.r3.u64 = r3;
        fn(ctx, base);
        ctx = saved;
    }

    // Number of menus (TabNavigations) with at least one visible button.
    int VisibleMenus(uint8_t* base, uint32_t* first = nullptr)
    {
        std::vector<uint32_t> navs;
        {
            std::lock_guard l(g_navMutex);
            navs = g_navs;
        }
        int n = 0;
        for (uint32_t nav : navs)
        {
            uint32_t begin, end, cur;
            if (!NavValid(base, nav, begin, end, cur)) continue;
            for (uint32_t it = begin; it < end; it += 4)
            {
                const uint32_t win = PPC_LOAD_U32(it);
                float l, t, r, b;
                if (Ptr(win) && WindowVisible(base, win) && WindowRect(base, win, l, t, r, b))
                {
                    if (n == 0 && first) *first = nav;
                    n++;
                    break;
                }
            }
        }
        return n;
    }

    // Returns 1 = a button is under the cursor (focused now), 0 = cursor inside a menu but on no button,
    // -1 = no navigable menu around the cursor.
    int MenuHover(PPCContext& ctx, uint8_t* base, float mx, float my, bool& changed)
    {
        changed = false;
        std::vector<uint32_t> navs;
        {
            std::lock_guard l(g_navMutex);
            navs = g_navs;
        }
        // prefer the menu that got pad input last
        const uint32_t last = g_lastNav;
        std::stable_partition(navs.begin(), navs.end(), [&](uint32_t n) { return n != last; });
        std::reverse(navs.begin(), navs.end());
        int result = -1;
        for (int pass = 0; pass < 2; pass++)
        for (uint32_t nav : navs)
        {
            uint32_t begin, end, cur;
            if (!NavValid(base, nav, begin, end, cur)) continue;
            float bl = 1e9f, bt = 1e9f, br = -1e9f, bb = -1e9f;
            bool any = false;
            // Step 12: the smallest item under the cursor wins. Character creation's class selector has a
            // rect covering the whole left panel, so "first item under the cursor" focused it instead of
            // Player Name / Pet Name and the click picked the class again (no keyboard).
            uint32_t hitIt = 0;
            float hitArea = 1e30f;
            for (uint32_t it = begin; it < end; it += 4)
            {
                const uint32_t win = PPC_LOAD_U32(it);
                if (!Ptr(win) || !WindowVisible(base, win) || base[win + 352] == 0) continue;
                float l, t, r, b;
                if (!WindowRect(base, win, l, t, r, b)) continue;
                any = true;
                bl = std::min(bl, l); bt = std::min(bt, t); br = std::max(br, r); bb = std::max(bb, b);
                if (pass == 1 && r - l < 80)
                    r += 260; // second pass: small widgets (check boxes) also take the label to their right
                if (mx >= l && mx < r && my >= t && my < b && (r - l) * (b - t) < hitArea)
                {
                    hitIt = it;
                    hitArea = (r - l) * (b - t);
                }
            }
            if (hitIt && base[nav + 144] != 0)
            {
                // Step 12: a screen that moves the focus itself (character creation) keeps its own
                // position too, so setting +16 is not enough: a click walks there with the D-pad (SeekStep).
                g_seekCandidateNav = nav;
                g_seekCandidateWin = PPC_LOAD_U32(hitIt);
                return 2;
            }
            if (hitIt)
            {
                if (hitIt != cur)
                {
                    const uint32_t win = PPC_LOAD_U32(hitIt);
                    const uint32_t old = PPC_LOAD_U32(cur);
                    PPC_STORE_U32(nav + 16, hitIt);
                    CallGuest(ctx, base, sub_825AE9E0, old);
                    CallGuest(ctx, base, sub_825AE920, win);
                    CallGuest(ctx, base, sub_82348508, win);
                    changed = true;
                }
                g_lastNav = nav;
                return 1;
            }
            if (pass == 1 && any && mx >= bl - 40 && mx < br + 40 && my >= bt - 40 && my < bb + 40)
            {
                result = 0;
                static const bool debug = getenv("TL_MOUSE_DEBUG") != nullptr;
                if (debug)
                    for (uint32_t it = begin; it < end; it += 4)
                    {
                        const uint32_t win = PPC_LOAD_U32(it);
                        float l = 0, t = 0, r = 0, b = 0;
                        const bool ok = Ptr(win) && WindowRect(base, win, l, t, r, b);
                    {
                        uint32_t root = win, depth = 0;
                        while (Ptr(root) && Ptr(PPC_LOAD_U32(root + 80)) && depth++ < 32) root = PPC_LOAD_U32(root + 80);
                        LOGFN("[mouse]   nav 0x{:08X} item 0x{:08X} vis {} en {} rect {} {:.0f},{:.0f}-{:.0f},{:.0f} root 0x{:08X} depth {}", nav, win,
                            Ptr(win) ? WindowVisible(base, win) : false, Ptr(win) ? base[win + 352] : 0, ok, l, t, r, b, root, depth);
                    }
                    }
            }
        }
        return result;
    }
}

// One step of the D-pad walk (g_seekNav / g_seekWin): Cross once the menu's focus is on the item.
static void SeekStep(uint8_t* base, double now)
{
    if (!g_seekNav || now < g_seekNext)
        return;
    const uint32_t curIt = PPC_LOAD_U32(g_seekNav + 16);
    const uint32_t cur = Ptr(curIt) ? PPC_LOAD_U32(curIt) : 0;
    if (cur == g_seekWin)
    {
        KbmInput::PickPulse(XAMINPUT_GAMEPAD_A, 0.0, 0.12);
        LOGFN("[mouse] menu click: reached the item in {} D-pad step(s), Cross", g_seekSteps);
        g_seekNav = 0;
        return;
    }
    float cl, ct, cr, cb, tl, tt, tr, tb;
    if (g_seekSteps >= 12 || !Ptr(cur) || !WindowRect(base, cur, cl, ct, cr, cb) || !WindowRect(base, g_seekWin, tl, tt, tr, tb))
    {
        LOGFN("[mouse] menu click: could not reach the item ({} steps)", g_seekSteps);
        g_seekNav = 0;
        return;
    }
    // same row (vertical overlap): left / right, otherwise up / down
    uint16_t dir;
    if (tt < cb && ct < tb)
        dir = (tl + tr) < (cl + cr) ? XAMINPUT_GAMEPAD_DPAD_LEFT : XAMINPUT_GAMEPAD_DPAD_RIGHT;
    else
        dir = (tt + tb) < (ct + cb) ? XAMINPUT_GAMEPAD_DPAD_UP : XAMINPUT_GAMEPAD_DPAD_DOWN;
    KbmInput::PickPulse(dir, 0.0, 0.08);
    g_seekSteps++;
    g_seekNext = now + 0.2;
}

double MousePick::AimTurnTime(float x, float y)
{
    AimState a;
    {
        std::lock_guard l(g_aimMutex);
        a = g_aim;
    }
    if (!a.valid || InputScript::Now() - a.time > 0.5)
        return 0.15; // not known: a medium turn
    float gx, gz;
    if (!Unproject(a.w, x, y, a.pos.y, gx, gz))
        return 0.15;
    const float dx = gx - a.pos.x, dz = gz - a.pos.z;
    const float dl = std::sqrt(dx * dx + dz * dz), fl = std::sqrt(a.fx * a.fx + a.fz * a.fz);
    if (dl < 0.5f || fl < 0.5f)
        return 0.0; // cursor on the hero
    const float cosA = std::clamp((dx * a.fx + dz * a.fz) / (dl * fl), -1.0f, 1.0f);
    const float deg = std::acos(cosA) * 57.2958f;
    if (deg < 20.0f)
        return 0.0;
    // measured: the hero turns ~106 deg in 0.1 s and ~146 deg in 0.18 s of left stick
    return 0.08 + double(deg) / 180.0 * 0.24; // (0.17 left the hero ~15 deg short after a full turn)
}

bool MousePick::IsAlive()
{
    return InputScript::Now() - g_lastUpdate.load() < 0.3;
}

bool MousePick::HasTarget()
{
    return g_hasTarget;
}

void MousePick::UpdateMenus(PPCContext& ctx, uint8_t* base)
{
    if (!Config::KeyboardMouse)
        return; // Step 13: controller only
    const double now = InputScript::Now();
    g_lastUpdate = now;
    const KbmInput::PickInput in = KbmInput::GetPickInput();
    if (KbmInput::IsMenuMode())
    {
        // Step 12e: a walk / attack still running when a menu opens must not keep its stick pushed (the
        // pause menu scrolled down by itself); MousePick::Update does not run while the game is paused.
        if (g_target || g_groundWalk || g_hasTarget)
        {
            g_target = 0; g_groundWalk = false; g_groundPending = false; g_hasTarget = false;
            KbmInput::PickStick(false, 0, 0);
        }
        SeekStep(base, now);
        const bool click = in.menuClickSerial != g_lastMenuClick;
        const bool moved = in.moveSerial != g_lastMove;
        g_lastMenuClick = in.menuClickSerial;
        g_lastMove = in.moveSerial;
        if ((click || moved) && in.inside)
        {
            MousePickFindMenuOfFocus(base);
            bool changed;
            const int hit = MenuHover(ctx, base, in.x, in.y, changed);
            if (changed)
                LOGFN("[mouse] menu focus -> button under {:.0f},{:.0f}", in.x, in.y);
            if (click)
            {
                static const bool debug = getenv("TL_MOUSE_DEBUG") != nullptr;
                if (debug)
                {
                    std::vector<uint32_t> navs;
                    {
                        std::lock_guard l(g_navMutex);
                        navs = g_navs;
                    }
                    LOGFN("[mouse]   all: {} menus, shown sheet 0x{:08X}", navs.size(), MousePickActiveSheet(base));
                    for (uint32_t nav : navs)
                    {
                        uint32_t b0, e0, c0;
                        if (!NavValid(base, nav, b0, e0, c0))
                        {
                            LOGFN("[mouse]   all: nav 0x{:08X} invalid: begin 0x{:08X} end 0x{:08X} cur 0x{:08X} off {}", nav,
                                PPC_LOAD_U32(nav), PPC_LOAD_U32(nav + 4), PPC_LOAD_U32(nav + 16), base[nav + 144]);
                            continue;
                        }
                        for (uint32_t it = b0; it < e0; it += 4)
                        {
                            const uint32_t win = PPC_LOAD_U32(it);
                            if (!Ptr(win)) continue;
                            uint32_t root = win, depth = 0;
                            while (Ptr(PPC_LOAD_U32(root + 80)) && depth++ < 32) root = PPC_LOAD_U32(root + 80);
                            float l = 0, t = 0, r = 0, b = 0;
                            const bool ok = WindowRect(base, win, l, t, r, b);
                            LOGFN("[mouse]   all: nav 0x{:08X} owner 0x{:08X} item 0x{:08X} vis {} rect {} {:.0f},{:.0f}-{:.0f},{:.0f} root 0x{:08X} depth {} {}",
                                nav, PPC_LOAD_U32(nav + 44), win, WindowVisible(base, win), ok, l, t, r, b, root, depth, it == c0 ? "(focus)" : "");
                        }
                    }
                }
                if (hit == 2)
                {
                    g_seekNav = g_seekCandidateNav;
                    g_seekWin = g_seekCandidateWin;
                    g_seekSteps = 0;
                    g_seekNext = now;
                    SeekStep(base, now);
                }
                else if (hit != 0)
                    KbmInput::PickPulse(XAMINPUT_GAMEPAD_A, 0.03, 0.12); // on the button (or no menu: old behaviour)
                LOGFN("[mouse] menu click at {:.0f},{:.0f}: {}", in.x, in.y, hit == 1 ? "button" : hit == 2 ? "item of a self-managed menu (D-pad walk)" :
                    hit == 0 ? "between buttons (ignored)" : "no menu button list (Cross)");
            }
        }
        return;
    }
    g_lastMenuClick = in.menuClickSerial;
    g_lastMove = in.moveSerial;
}

// Step 11 test helper: pipe command "units" logs every live unit (address, class, position, health,
// owner, 1280x720 screen position) with a guessed name (first UTF-16 strings the object points to).
static std::atomic<bool> g_dumpUnits{ false };
void MousePick::RequestUnitDump() { g_dumpUnits = true; }

static std::string GuessStrings(uint8_t* base, uint32_t u)
{
    std::string out;
    int found = 0;
    auto readW = [&](uint32_t p, std::string& s) -> bool
    {
        s.clear();
        for (int i = 0; i < 40; i++)
        {
            const uint16_t c = PPC_LOAD_U16(p + i * 2);
            if (c == 0) return s.size() >= 3;
            if (c < 32 || c > 126) return false;
            s += char(c);
        }
        return false;
    };
    for (uint32_t off = 0; off < 0x700 && found < 3; off += 4)
    {
        const uint32_t p = PPC_LOAD_U32(u + off);
        std::string s;
        if (Ptr(p) && readW(p, s))
        {
            out += fmt::format(" +{}:\"{}\"", off, s);
            found++;
        }
    }
    return out;
}

static void DumpUnits(uint8_t* base, uint32_t game)
{
    World w;
    const bool haveWorld = GetWorld(base, game, w);
    std::vector<uint32_t> units;
    {
        std::lock_guard l(g_unitMutex);
        units.assign(g_units.begin(), g_units.end());
    }
    Vec3 pp = haveWorld ? Pos(base, w.player) : Vec3{};
    LOGFN("[units] {} units, player 0x{:08X} at {:.1f} {:.1f} {:.1f}", units.size(), w.player, pp.x, pp.y, pp.z);
    for (uint32_t u : units)
    {
        if (!Ptr(u)) continue;
        const uint32_t vt = PPC_LOAD_U32(u);
        const Vec3 p = Pos(base, u);
        float sx = -1, sy = -1;
        if (haveWorld) Project(w.V, w.P, p, sx, sy);
        const bool ch = vt == kVtMonster || vt == kVtPlayer;
        const float dist = std::sqrt((p.x - pp.x) * (p.x - pp.x) + (p.z - pp.z) * (p.z - pp.z));
        // non-characters: first float triple within 40 units of the hero (position field search)
        std::string nearStr;
        if (!ch && haveWorld)
            for (uint32_t off = 4; off < 0x600; off += 4)
            {
                const float x = F(base, u + off), y = F(base, u + off + 4), z = F(base, u + off + 8);
                if (std::abs(x - pp.x) < 40 && std::abs(z - pp.z) < 40 && std::abs(y - pp.y) < 5 && (std::abs(x) > 0.5f || std::abs(z) > 0.5f))
                {
                    nearStr = fmt::format(" near@+{} {:.1f} {:.1f} {:.1f}", off, x, y, z);
                    break;
                }
            }
        LOGFN("[units] 0x{:08X} vt {:08X} pos {:.1f} {:.1f} {:.1f} d {:.1f} scr {:.0f},{:.0f} hp {:.0f}/{:.0f} owner {:08X}{}{}", u, vt, p.x, p.y, p.z, dist, sx, sy,
            ch ? F(base, u + 892) : 0.0f, ch ? F(base, u + 896) : 0.0f, vt == kVtMonster ? PPC_LOAD_U32(u + 1444) : 0, GuessStrings(base, u), nearStr);
    }
}

// Step 11 test helper: pipe command "goto <name|hex address>" = the hero walks to that unit and presses
// Cross there (same path as a mouse click on it). Name = substring of the unit's +48 / +1028 name.
static std::mutex g_gotoMutex;
static std::string g_gotoRequest;
void MousePick::RequestGoto(const std::string& what)
{
    std::lock_guard l(g_gotoMutex);
    g_gotoRequest = what;
}

// position of a non-character unit: +436 like characters when sane, else +112 (portals, triggers)
static Vec3 UnitPos(uint8_t* base, uint32_t u)
{
    auto sane = [](const Vec3& v) { return std::abs(v.x) < 5000 && std::abs(v.y) < 500 && std::abs(v.z) < 5000 && (std::abs(v.x) > 0.01f || std::abs(v.z) > 0.01f); };
    const Vec3 p = Pos(base, u);
    if (sane(p)) return p;
    const Vec3 q{ F(base, u + 112), F(base, u + 116), F(base, u + 120) };
    return sane(q) ? q : p;
}

static uint32_t FindUnit(uint8_t* base, const std::string& what)
{
    const uint32_t addr = uint32_t(strtoul(what.c_str(), nullptr, 16));
    std::vector<uint32_t> units;
    {
        std::lock_guard l(g_unitMutex);
        units.assign(g_units.begin(), g_units.end());
    }
    for (uint32_t u : units)
        if (u == addr) return u;
    auto wstr = [&](uint32_t p)
    {
        std::string s;
        if (!Ptr(p)) return s;
        for (int i = 0; i < 40; i++)
        {
            const uint16_t c = PPC_LOAD_U16(p + i * 2);
            if (c == 0 || c > 126) break;
            s += char(tolower(c));
        }
        return s;
    };
    std::string low = what;
    for (auto& c : low) c = char(tolower(c));
    for (uint32_t u : units)
    {
        if (!Ptr(u) || PPC_LOAD_U32(u) != kVtMonster) continue;
        if (wstr(PPC_LOAD_U32(u + 48)).find(low) != std::string::npos || wstr(PPC_LOAD_U32(u + 1028)).find(low) != std::string::npos)
            return u;
    }
    // other units (items on the ground, chests, doors, fishing holes ...): name at +432 / +516, sane position
    for (uint32_t u : units)
    {
        if (!Ptr(u) || PPC_LOAD_U32(u) == kVtMonster || PPC_LOAD_U32(u) == kVtPlayer) continue;
        const Vec3 p = UnitPos(base, u);
        if (!(std::abs(p.x) < 5000 && std::abs(p.z) < 5000) || (std::abs(p.x) < 0.01f && std::abs(p.z) < 0.01f)) continue;
        if (wstr(PPC_LOAD_U32(u + 432)).find(low) != std::string::npos || wstr(PPC_LOAD_U32(u + 516)).find(low) != std::string::npos ||
            wstr(PPC_LOAD_U32(u + 48)).find(low) != std::string::npos)
            return u;
    }
    return 0;
}

void MousePick::Update(PPCContext& ctx, uint8_t* base, uint32_t game)
{
    if (!Config::KeyboardMouse && !g_dumpUnits && g_gotoRequest.empty())
        return; // Step 13: controller only (the test helpers "units" / "goto" still work)
    if (g_dumpUnits.exchange(false))
        DumpUnits(base, game);
    {
        std::string req;
        {
            std::lock_guard l(g_gotoMutex);
            req.swap(g_gotoRequest);
        }
        if (!req.empty())
        {
            float gx = 0, gz = 0;
            const bool xy = sscanf(req.c_str(), "xy %f %f", &gx, &gz) == 2;
            const uint32_t u = xy ? 0 : FindUnit(base, req);
            LOGFN("[mouse] goto \"{}\": unit 0x{:08X}", req, u);
            if (xy || (u && PPC_LOAD_U32(u) != kVtMonster))
            {
                // not a character: walk to its spot, Cross on arrival (ground-click path)
                const Vec3 p = xy ? Vec3{ gx, 0, gz } : UnitPos(base, u);
                g_target = 0; g_groundPending = false;
                g_groundX = p.x; g_groundZ = p.z;
                g_groundWalk = true;
                g_groundProgressTime = InputScript::Now();
                g_groundSince = g_groundProgressTime + 19.0; // long walk allowed (25 s instead of 6 s)
                g_groundBest = 1e9f;
                g_hasTarget = true;
                LOGFN("[mouse] goto: walking to ({:.1f}, {:.1f})", p.x, p.z);
            }
            else if (u)
            {
                g_groundWalk = false; g_groundPending = false;
                g_target = u; g_targetHostile = false; g_probeTime = 0; g_targetHeld = false; g_targetDone = false;
                g_nextAction = InputScript::Now(); g_targetSince = InputScript::Now(); g_hasTarget = true;
                g_lastPressSerial = KbmInput::GetPickInput().pressSerial;
            }
        }
    }
    const double now = InputScript::Now();
    const KbmInput::PickInput in = KbmInput::GetPickInput();
    if (KbmInput::IsMenuMode())
    {
        if (g_target || g_groundWalk) { g_target = 0; g_groundWalk = false; g_hasTarget = false; KbmInput::PickStick(false, 0, 0); }
        g_groundPending = false;
        g_lastPressSerial = in.pressSerial;
        return;
    }

    static const bool debug = getenv("TL_MOUSE_DEBUG") != nullptr;
    World w;
    const bool haveWorld = GetWorld(base, game, w);
    if (haveWorld)
    {
        // Step 12f: camera + hero facing for AimTurnTime (other threads). The hero's rotation matrix at
        // +148 / +156 gives his facing on the ground as (-m156, m148) in world x / z (measured).
        std::lock_guard l(g_aimMutex);
        g_aim.valid = true;
        g_aim.w = w;
        g_aim.pos = Pos(base, w.player);
        g_aim.fx = -F(base, w.player + 156);
        g_aim.fz = F(base, w.player + 148);
        g_aim.time = now;
    }
    else
    {
        std::lock_guard l(g_aimMutex);
        g_aim.valid = false;
    }
    if (debug && in.pressSerial != g_lastPressSerial)
    {
        size_t n = 0, mon = 0;
        {
            std::lock_guard l(g_unitMutex);
            n = g_units.size();
            for (uint32_t u : g_units) if (Ptr(u) && PPC_LOAD_U32(u) == kVtMonster) mon++;
        }
        const uint32_t console = Ptr(game) ? PPC_LOAD_U32(game + 5312) : 0;
        const uint32_t client = Ptr(console) ? PPC_LOAD_U32(console + 48) : 0;
        uint32_t firstNav = 0;
        const int menus = VisibleMenus(base, &firstNav);
        LOGFN("[mouse] press: {} visible menus (first 0x{:08X})", menus, firstNav);
        LOGFN("[mouse] press at {:.0f},{:.0f}: world {} (game 0x{:08X} console 0x{:08X} client 0x{:08X} player 0x{:08X}), units {} monsters {}",
            in.x, in.y, haveWorld, game, console, client, Ptr(client) ? PPC_LOAD_U32(client + 44) : 0, n, mon);
        if (haveWorld)
        {
            std::lock_guard l(g_unitMutex);
            for (uint32_t u : g_units)
            {
                if (!Ptr(u) || PPC_LOAD_U32(u) != kVtMonster) continue;
                float fx, fy;
                if (Project(w.V, w.P, Pos(base, u), fx, fy) && std::abs(fx - in.x) < 300 && std::abs(fy - in.y) < 300)
                    LOGFN("[mouse]   monster 0x{:08X} at {:.0f},{:.0f} hp {:.0f} b617 {} b1296 {} owner 0x{:08X}", u, fx, fy, F(base, u + 892), base[u + 617], base[u + 1296], PPC_LOAD_U32(u + 1444));
            }
            std::map<uint32_t, int> classes;
            for (uint32_t u : g_units) if (Ptr(u)) classes[PPC_LOAD_U32(u)]++;
            for (auto [vt, n] : classes) LOGFN("[mouse]   class vt 0x{:08X}: {}", vt, n);
            for (uint32_t u : g_units)
            {
                if (!Ptr(u)) continue;
                const uint32_t vt = PPC_LOAD_U32(u);
                if (vt == kVtMonster || vt == kVtPlayer) continue;
                for (uint32_t off : { 112u, 436u })
                {
                    Vec3 q; uint32_t x = PPC_LOAD_U32(u + off), y = PPC_LOAD_U32(u + off + 4), z = PPC_LOAD_U32(u + off + 8);
                    memcpy(&q.x, &x, 4); memcpy(&q.y, &y, 4); memcpy(&q.z, &z, 4);
                    float fx, fy;
                    if (std::abs(q.x) < 5000 && std::abs(q.z) < 5000 && Project(w.V, w.P, q, fx, fy) && std::abs(fx - in.x) < 150 && std::abs(fy - in.y) < 150)
                        LOGFN("[mouse]   unit 0x{:08X} vt 0x{:08X} +{} at {:.0f},{:.0f}", u, vt, off, fx, fy);
                }
            }
            float hx, hy;
            Project(w.V, w.P, Pos(base, w.player), hx, hy);
            LOGFN("[mouse]   player at {:.0f},{:.0f}", hx, hy);
        }
    }
    if (!haveWorld)
    {
        if (g_target || g_groundWalk) { g_target = 0; g_groundWalk = false; g_hasTarget = false; KbmInput::PickStick(false, 0, 0); }
        g_groundPending = false;
        g_lastPressSerial = in.pressSerial;
        return;
    }

    // a new left press in gameplay: pick what is under the cursor
    if (in.pressSerial != g_lastPressSerial)
    {
        g_lastPressSerial = in.pressSerial;
        // under the cursor, else the closest one within 45 px (small, fast monsters are hard to hit exactly)
        uint32_t u = in.inside && !in.standStill ? PickMonster(base, w, in.x, in.y) : 0;
        if (!u && in.inside && !in.standStill)
            u = PickMonster(base, w, in.x, in.y, 45.0f);
        if (u && u == g_target)
        {
            // Step 12: clicking the monster already being attacked again: keep going (before, every click
            // started over with the 0.45 s "is it a shopkeeper?" Cross test, so fast clicks never swung)
            g_targetHeld = true;
            g_targetDone = false;
            g_targetSince = now;
        }
        else if (u)
        {
            g_groundWalk = false;
            g_groundPending = false;
            g_target = u;
            // Step 12: the team tells monsters from NPCs at once; only an unknown team needs the Cross test
            const uint32_t team = Team(base, u);
            g_targetHostile = team == kTeamMonster;
            g_probeTime = 0;
            g_targetHeld = true;
            g_targetDone = false;
            g_nextAction = now;
            g_targetSince = now;
            g_hasTarget = true;
            LOGFN("[mouse] target 0x{:08X} (health {:.0f}/{}, team {})", u, F(base, u + 892), PPC_LOAD_U32(u + 896), team);
        }
        else
        {
            if (g_target) { g_target = 0; g_hasTarget = false; KbmInput::PickStick(false, 0, 0); }
            if (g_groundWalk)
            {
                // Step 12d: a new press ends the walk to the last clicked spot at once. Before, its stick
                // stayed on (and "has target" stayed true, which turns off walking towards the held
                // cursor), so the hero kept going the old way until the button was released.
                g_groundWalk = false;
                g_hasTarget = false;
                KbmInput::PickStick(false, 0, 0);
            }
            const Vec3 hp = Pos(base, w.player);
            g_groundPending = in.inside && !in.standStill && Unproject(w, in.x, in.y, hp.y, g_groundX, g_groundZ);
            g_groundPressTime = now;
        }
    }

    // ground click released quickly: walk to the spot, then Cross. Step 12d: "quickly" was 0.35 s, so a
    // normal click of ~0.4 s (the author: click a point, then click behind to turn back) did nothing at all.
    constexpr double kClickMaxTime = 0.6;
    if (g_groundPending && !in.leftHeld)
    {
        g_groundPending = false;
        const Vec3 hp = Pos(base, w.player);
        const float dx = g_groundX - hp.x, dz = g_groundZ - hp.z;
        if (now - g_groundPressTime < kClickMaxTime && std::sqrt(dx * dx + dz * dz) > 1.2f)
        {
            g_groundWalk = true;
            g_groundSince = g_groundProgressTime = now;
            g_groundBest = 1e9f;
            g_hasTarget = true;
            LOGFN("[mouse] walk to the clicked spot ({:.1f}, {:.1f}), {:.1f} away", g_groundX, g_groundZ, std::sqrt(dx * dx + dz * dz));
        }
    }
    else if (g_groundPending && now - g_groundPressTime > kClickMaxTime)
        g_groundPending = false; // held: kbm_input walks towards the cursor
    if (g_groundWalk)
    {
        const Vec3 hp = Pos(base, w.player);
        const float dx = g_groundX - hp.x, dz = g_groundZ - hp.z;
        const float dist = std::sqrt(dx * dx + dz * dz);
        if (dist < g_groundBest - 0.05f) { g_groundBest = dist; g_groundProgressTime = now; }
        const bool arrived = dist < 0.9f;
        const bool stuck = now - g_groundProgressTime > 0.4; // blocked (e.g. by the stairs / chest itself)
        if (arrived || stuck || now - g_groundSince > 6.0 || in.leftHeld)
        {
            g_groundWalk = false;
            g_hasTarget = g_target != 0;
            KbmInput::PickStick(false, 0, 0);
            if (!in.leftHeld && (arrived || stuck))
                KbmInput::PickPulse(XAMINPUT_GAMEPAD_A, 0.02, 0.12);
            LOGFN("[mouse] clicked spot: {} ({:.1f} away){}", arrived ? "arrived" : stuck ? "blocked" : "stopped", dist, !in.leftHeld && (arrived || stuck) ? ", Cross" : "");
        }
        else
        {
            float sx, sy;
            WorldToStick(w, dx, dz, sx, sy);
            KbmInput::PickStick(true, sx, sy);
        }
        return;
    }
    if (!g_target && in.leftHeld && in.inside && !in.standStill && !g_groundPending && now - g_lastHoldPick > 0.1)
    {
        // holding the button (walking towards the cursor): a monster under the cursor is attacked
        g_lastHoldPick = now;
        if (const uint32_t u = PickMonster(base, w, in.x, in.y))
        {
            g_target = u; g_targetHostile = Team(base, u) == kTeamMonster; g_probeTime = 0; g_targetHeld = true; g_targetDone = false;
            g_nextAction = now; g_targetSince = now; g_hasTarget = true;
            LOGFN("[mouse] target 0x{:08X} under the held cursor (health {:.0f})", u, F(base, u + 892));
        }
    }
    if (!g_target)
        return;
    if (!in.leftHeld)
        g_targetHeld = false;

    if (!Alive(base, g_target) && g_targetHeld && g_targetHostile && in.leftHeld && in.inside)
    {
        // holding the button: go on with the next monster under the cursor (PC behaviour)
        const uint32_t next = PickMonster(base, w, in.x, in.y);
        if (next)
        {
            LOGFN("[mouse] target 0x{:08X} dead, next 0x{:08X}", g_target, next);
            g_target = next; g_targetDone = false; g_targetSince = now; g_nextAction = now;
            g_targetHostile = true; g_probeTime = now; // a monster group: no need to probe again
        }
    }
    // Step 12: a single click on a monster keeps attacking it until it dies (another click, a key move or
    // 20 s end it); talking to an NPC still ends after the one Cross.
    const bool keepAttacking = g_targetHostile && Team(base, g_target) == kTeamMonster;
    if (!Alive(base, g_target) || (g_targetDone && !g_targetHeld && !keepAttacking) || now - g_targetSince > 20.0)
    {
        LOGFN("[mouse] target 0x{:08X} done ({})", g_target, Alive(base, g_target) ? "released" : "dead / gone");
        g_target = 0; g_hasTarget = false; KbmInput::PickStick(false, 0, 0);
        return;
    }

    const Vec3 hp = Pos(base, w.player), tp = Pos(base, g_target);
    const float dx = tp.x - hp.x, dz = tp.z - hp.z;
    const float dist = std::sqrt(dx * dx + dz * dz);
    float sx, sy;
    WorldToStick(w, dx, dz, sx, sy);
    const float reach = g_targetHostile ? 3.0f : 1.9f; // talking needs the hero right next to the NPC
    static double lastDebug = 0;
    if (debug && now - lastDebug > 0.5)
    {
        lastDebug = now;
        LOGFN("[mouse] target 0x{:08X}: dist {:.1f} reach {:.1f} hostile {} done {} held {} hp {:.0f}", g_target, dist, reach,
            g_targetHostile, g_targetDone, g_targetHeld, F(base, g_target + 892));
    }
    if (dist > reach)
    {
        KbmInput::PickStick(true, sx, sy); // walk to it
        return;
    }
    // in reach: face it and attack (Square) / talk (Cross); repeat while held on a monster
    KbmInput::PickStick(false, 0, 0);
    if (!g_targetHostile && g_probeTime == 0)
    {
        // first contact with a neutral (town NPCs, but also barrels and crates): Cross (talks to an NPC -
        // that switches to menu mode and ends the target), Square 0.45 s later if nothing opened
        KbmInput::PickPulse(XAMINPUT_GAMEPAD_A, 0.02, 0.15);
        g_probeTime = now;
        g_nextAction = now + 0.45;
        return;
    }
    if (!g_targetHostile)
    {
        if (now < g_probeTime + 0.45)
            return;
        g_targetHostile = true; // nothing opened: a monster
        LOGFN("[mouse] target 0x{:08X} is a monster: attacking", g_target);
    }
    if (now >= g_nextAction)
    {
        KbmInput::PickPulse(0, 0.0, 0.10, sx * 0.35f, sy * 0.35f, true);  // turn towards it
        KbmInput::PickPulse(XAMINPUT_GAMEPAD_X, 0.06, 0.20);               // Square = attack
        if (debug) LOGFN("[mouse] target 0x{:08X}: attack (Square)", g_target);
        g_nextAction = now + 0.45;
        g_targetDone = true;
    }
}

// ---------------------------------------------------------------------------------------------------
// Guest hooks

PPC_FUNC_IMPL(__imp__sub_8227FB98);
PPC_FUNC(sub_8227FB98) // CBaseUnit::CBaseUnit
{
    const uint32_t self = ctx.r3.u32;
    __imp__sub_8227FB98(ctx, base);
    std::lock_guard l(g_unitMutex);
    g_units.insert(self);
}

PPC_FUNC_IMPL(__imp__sub_8227FDB8);
PPC_FUNC(sub_8227FDB8) // CBaseUnit::~CBaseUnit
{
    {
        std::lock_guard l(g_unitMutex);
        g_units.erase(ctx.r3.u32);
    }
    __imp__sub_8227FDB8(ctx, base);
}

static void RegisterNav(uint32_t nav)
{
    std::lock_guard l(g_navMutex);
    std::erase(g_navs, nav);
    g_navs.push_back(nav);
    if (g_navs.size() > 256)
        g_navs.erase(g_navs.begin());
}

PPC_FUNC_IMPL(__imp__sub_82346D10);
PPC_FUNC(sub_82346D10) { RegisterNav(ctx.r3.u32); __imp__sub_82346D10(ctx, base); }
PPC_FUNC_IMPL(__imp__sub_82346F98);
PPC_FUNC(sub_82346F98) { RegisterNav(ctx.r3.u32); __imp__sub_82346F98(ctx, base); }
PPC_FUNC_IMPL(__imp__sub_823471C8);
PPC_FUNC(sub_823471C8) { RegisterNav(ctx.r3.u32); __imp__sub_823471C8(ctx, base); }

// Step 12: CEGUI::System::setGUISheet(this, sheet) - the shown sheet is System +48. Menus whose windows
// are not under it (e.g. the main menu while character creation is up) are not on screen.
static std::atomic<uint32_t> g_ceguiSystem{ 0 };
PPC_FUNC_IMPL(__imp__sub_825A7908);
PPC_FUNC(sub_825A7908)
{
    g_ceguiSystem = ctx.r3.u32;
    StartupOnGuiSheet(ctx.r4.u32); // Step 17c: startup logo / title transition (kernel/debug_hooks.cpp)
    __imp__sub_825A7908(ctx, base);
}

uint32_t MousePickActiveSheet(uint8_t* base)
{
    const uint32_t sys = g_ceguiSystem;
    return Ptr(sys) ? PPC_LOAD_U32(sys + 48) : 0;
}

PPC_FUNC_IMPL(__imp__sub_82347798);
// Step 12e: menus whose TabNavigation was not made by the three init functions above (it is a copy of
// one: the title menu with Continue, character creation) were unknown until a pad event reached them.
static void RegisterNavIfNew(uint32_t nav)
{
    std::lock_guard l(g_navMutex);
    if (std::find(g_navs.begin(), g_navs.end(), nav) == g_navs.end())
    {
        g_navs.push_back(nav);
        LOGFN("[mouse] menu 0x{:08X} found", nav);
    }
}

// The window the game last focused (CEGUI Window::activate, sub_825AE920). Used to find the menu that
// owns it when it is in no known TabNavigation (FindNavOf, a memory scan, once per window).
static std::atomic<uint32_t> g_lastFocusWin{ 0 };
PPC_FUNC_IMPL(__imp__sub_825AE920);
PPC_FUNC(sub_825AE920)
{
    g_lastFocusWin = ctx.r3.u32;
    __imp__sub_825AE920(ctx, base);
}

static bool NavHasWindow(uint8_t* base, uint32_t nav, uint32_t win)
{
    const uint32_t b = PPC_LOAD_U32(nav), e = PPC_LOAD_U32(nav + 4);
    if (!Ptr(b) || e < b || e - b > 4 * 256) return false;
    for (uint32_t it = b; it < e; it += 4)
        if (PPC_LOAD_U32(it) == win) return true;
    return false;
}

void MousePickFindMenuOfFocus(uint8_t* base)
{
    static std::unordered_set<uint32_t> tried;
    const uint32_t win = g_lastFocusWin;
    static const bool debug = getenv("TL_MOUSE_DEBUG") != nullptr;
    if (debug)
        LOGFN("[mouse] last focused window 0x{:08X}{}", win, tried.count(win) ? " (searched before)" : "");
    if (!Ptr(win) || tried.count(win))
        return;
    {
        std::lock_guard l(g_navMutex);
        for (uint32_t nav : g_navs)
            if (NavHasWindow(base, nav, win))
            {
                if (debug) LOGFN("[mouse]   it is in known menu 0x{:08X}", nav);
                return;
            }
    }
    tried.insert(win);
    // 1) where the window pointer is stored (a TabNavigation's item vector)
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<uint32_t> slots;
    const uint32_t lo = 0x40000000, hi = 0x50000000;
    const uint32_t key = ByteSwap(win);
    for (uint32_t a = lo; a < hi; a += 4)
        if (*(const uint32_t*)(base + a) == key) { slots.push_back(a); if (slots.size() > 64) break; }
    if (slots.empty()) return;
    const uint32_t sMin = slots.front() >= 1024 ? slots.front() - 1024 : 0, sMax = slots.back();
    // 2) a TabNavigation: +0 begin <= slot < +4 end, +16 inside [begin, end)
    int found = 0;
    for (uint32_t a = lo; a < hi; a += 4)
    {
        const uint32_t v = ByteSwap(*(const uint32_t*)(base + a));
        if (v < sMin || v > sMax || (v & 3)) continue;
        const uint32_t e = PPC_LOAD_U32(a + 4), cur = PPC_LOAD_U32(a + 16);
        if (e <= v || e - v > 4 * 256 || cur < v || cur >= e || ((cur - v) & 3)) continue;
        bool has = false;
        for (uint32_t s : slots) if (s >= v && s < e) has = true;
        if (!has) continue;
        RegisterNavIfNew(a);
        found++;
    }
    LOGFN("[mouse] menu search for focused window 0x{:08X}: {} found ({:.0f} ms)", win, found,
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}

PPC_FUNC(sub_82347798) // TabNavigation: CEGUI GamepadButtonDown handler
{
    g_lastNav = ctx.r3.u32;
    RegisterNavIfNew(ctx.r3.u32);
    static const bool debug = getenv("TL_MOUSE_DEBUG") != nullptr;
    if (debug)
    {
        const uint32_t nav = ctx.r3.u32, args = ctx.r4.u32, cur = PPC_LOAD_U32(nav + 16);
        LOGFN("[mouse] nav 0x{:08X} button {} (+16 {}) event window 0x{:08X} owner 0x{:08X} focus 0x{:08X}",
            nav, PPC_LOAD_U32(args + 12), PPC_LOAD_U32(args + 16), PPC_LOAD_U32(args + 8), PPC_LOAD_U32(nav + 44),
            Ptr(cur) ? PPC_LOAD_U32(cur) : 0);
    }
    __imp__sub_82347798(ctx, base);
}
