# Building Torchlight Recompiled

This repository holds the port's own source code. It holds **no game files and no code translated from the
game**: you make those on your own PC, from your own copy of Torchlight for Xbox 360 (Xbox Live Arcade, title
ID 58410A7E, version 1.15).

## You need

- Windows 10 or 11, 64-bit
- Visual Studio 2022 with "Desktop development with C++" and "C++ Clang tools for Windows"
- CMake 3.20 or newer, Ninja, Git and Python 3 (all on PATH)

## Steps

Run these from the repository folder.

1. **Unpack your game** (the package file from the 58410A7E folder):

       python tools\stfs_extract.py "path\to\your\package" extracted --no-pause

2. **Get and build the tools.** Downloads XenonRecomp, XenosRecomp and UnleashedRecomp at fixed versions and
   applies the changes in `patches`:

       tools\setup_tools.bat

3. **Translate the game's code to C++** into `builds\ppc_local`:

       powershell -ExecutionPolicy Bypass -File src\config\run_recomp.ps1

4. **Compile the translated code.** This is the slow step:

       src\ppc_lib\build_local.bat

5. **Build the programs** into `builds\runtime`:

       src\build.bat

## Running your build

Make a folder named `game` next to `TorchlightRecomp.exe`, put your own game package in it and start the exe.
It imports the game the same way as the release does. The AI-upscaled menus need Real-ESRGAN
(realesrgan-ncnn-vulkan with the realesrgan-x4plus-anime model) in `tools\upscaler`, as in the release.

An app icon is optional: `src\tools\icon\make_icon.py` makes one from your own game's art.

## What is where

| Folder | What |
|---|---|
| `src\runtime` | The runtime: kernel, graphics, audio, input, menus, installer. Based on UnleashedRecomp |
| `src\config` | XenonRecomp settings and jump tables (addresses only) |
| `src\ppc_lib` | Build script for the translated code |
| `src\settings_stub` | Settings.exe |
| `src\tools` | Small helper tools |
| `patches` | Our changes to XenonRecomp and plume |
