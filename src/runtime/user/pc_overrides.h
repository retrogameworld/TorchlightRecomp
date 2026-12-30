#pragma once

// Step 7 - PC polish: replaces Xbox 360 / Xbox LIVE wording and Xbox button names with PC /
// PlayStation wording, and removes the Xbox LIVE-only menu entries (Achievements, Leaderboards,
// Set Storage Device).
//
// Nothing from the game is shipped: at startup the runtime reads the player's own game files and
// writes the results into <user>/game_overlay (which shadows game:\ for the game):
//  * translations/translation.dat.adm: an English "translation" table in the game's own ADM format.
//    The English text keys are taken from the game's fr/de/es translation tables (they list every
//    English string the game translates); our rules below turn them into PC wording.
//  * media/ui/{mainmenu,optionsmenu,settingsmenu_xenon}.uilayout: copies of the game's layouts
//    (read from pak.zip) with the Xbox LIVE buttons removed and the remaining buttons moved up.
// With pc_strings = false and button_style = "xbox" the files are rewritten unchanged/empty
// (never deleted), so the game looks exactly like the original.
namespace PcOverrides
{
    void Apply();

    // Minimal read-only zip reader (stored + deflate), used for pak.zip.
    bool ReadZipEntry(const std::filesystem::path& zip, std::string_view name, std::vector<uint8_t>& out);
    std::vector<std::string> ListZipEntries(const std::filesystem::path& zip, std::string_view prefix); // Step 36
}
