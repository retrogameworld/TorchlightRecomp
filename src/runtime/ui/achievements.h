#pragma once

// Step 9b - local achievements.
//
// The game unlocks achievements with XUserWriteAchievements, which reaches the runtime as
// XMsgStartIORequest(app 0xFB, message 0xB0008, { count, XUSER_ACHIEVEMENT* }). Unlocks are stored per
// profile in <user>/achievements/<xuid>.txt ("id unix_time" lines). Names, descriptions, points and
// icons come from the game's own XDBF title data (the "58410A7E" resource in default.xex, read from
// guest memory at runtime; the PNG icons are the same as extracted/achievement_image_*.png).
// A Torchlight-styled toast shows each new unlock; the game's "Achievements" menu entry
// (XamShowAchievementsUI) opens our list with locked / unlocked state.
struct ImDrawList;

namespace Achievements
{
    void Unlock(uint32_t id, const char* source);
    void OpenList();             // XamShowAchievementsUI
    bool IsListOpen();

    // Render thread: toast + list (inside the overlay ImGui frame).
    bool WantsDraw();
    void Draw(ImDrawList* dl, float W, float H, float u, double now);

    // Icons for the font atlas (settings_menu.cpp BuildFonts): count and RGBA8 pixels (64x64).
    int IconCount();
    bool IconPixels(int index, int& w, int& h, std::vector<uint8_t>& rgba);
}
