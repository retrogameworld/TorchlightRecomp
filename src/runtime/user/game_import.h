#pragma once

// Step 36 - shareable build: the release folder without any game data. On the first start the player puts
// their own copy of the game into the "game" folder next to the exe; GameImport unpacks it (STFS package from a
// console / Xenia, or an already unpacked folder), checks that it is the exact version this build was
// recompiled from, makes the AI-upscaled UI images on the player's own GPU (Real-ESRGAN, carried inside
// TorchlightRecomp.exe) and writes Torchlight.pak - the same result as the full release folder.
namespace GameImport
{
    // true when <exe>/game exists and there is no Torchlight.pak yet
    bool Needed(const std::filesystem::path& exeRoot);
    std::filesystem::path InputFolder(const std::filesystem::path& exeRoot);

    enum class SourceKind { None, Package, Folder };
    struct Source
    {
        SourceKind kind = SourceKind::None;
        std::filesystem::path path;
    };
    // Looks for an STFS package with Torchlight's title ID, or a folder with default.xex + pak.zip.
    Source Find(const std::filesystem::path& exeRoot);

    // progress(0..1, what is happening). Returns false with a message the player can read.
    using ProgressFn = std::function<void(float, const std::string&)>;
    bool Run(const std::filesystem::path& exeRoot, const Source& source, const ProgressFn& progress, std::string& error);

    // Step 38: art for the first-start window: pak.zip of the source (a package: only pak.zip is unpacked,
    // into %TEMP%); empty if it cannot be read. ClearPreview removes that copy.
    std::filesystem::path PreviewZip(const Source& source);
    void ClearPreview();
    bool DecodeDds(const std::vector<uint8_t>& dds, int& w, int& h, std::vector<uint8_t>& rgba); // DXT1 / DXT3 -> RGBA

    // Upscaler files go next to the exe in tools\upscaler (2026-11-30; before that they were appended
    // to TorchlightRecomp.exe with magic "TLTOOLS1", which the import still reads as a fallback).
    // --make-shareable <out folder> <release folder> <readme>: writes the shareable folder.
    // --make-shareable <out> <release> <readme> [--with-cover]: --with-cover adds the author's cover picture (private copy only).
    bool MakeShareable(const std::filesystem::path& out, const std::filesystem::path& release, const std::filesystem::path& readme, bool withCover);
}
