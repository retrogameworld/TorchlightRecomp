#pragma once

// Step 10 - real mouse picking for the PC controls (see mouse_pick.cpp).
//  * Gameplay: left click / hold on a monster walks to it and attacks (Square) until it dies or the
//    button is released; on an NPC it walks there and talks (Cross).
//  * Menus: the mouse hovers / clicks the game's own menu buttons (the game's TabNavigation focus is
//    moved to the button under the cursor, then Cross is pressed on it).
// Everything that touches guest objects runs on the game's main thread (Update, called from the
// per-frame update hook in kernel/debug_hooks.cpp).

struct PPCContext;

namespace MousePick
{
    // Main guest thread, once per frame, after the game's update. game = r3 of sub_821A83C8.
    void Update(PPCContext& ctx, uint8_t* base, uint32_t game);

    // Main guest thread, once per presented frame (D3D Swap / Present hooks, also on the title screen):
    // mouse hover / clicks on the game's menu buttons.
    void UpdateMenus(PPCContext& ctx, uint8_t* base);

    // True while UpdateMenus ran in the last 0.3 s (otherwise kbm_input keeps its old fallback behaviour).
    bool IsAlive();

    // Gameplay: true while a picked target drives the hero (kbm_input then leaves stick / Cross alone).
    bool HasTarget();

    // Step 12f: how long an aimed skill / attack must first turn the hero (left stick) so it goes towards
    // the cursor at (x, y) (1280x720 units): 0 = already facing it, up to ~0.25 s for 180 degrees.
    double AimTurnTime(float x, float y);

    // Step 11 test helper (pipe command "units"): log every live unit on the next Update.
    void RequestUnitDump();
    // Step 11 test helper (pipe command "goto <name|hex>"): walk to that unit and press Cross.
    void RequestGoto(const std::string& what);
}
