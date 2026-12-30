#pragma once

// Scripted test input (--input-script <file>) and keyboard-to-pad mapping.
//
// Script lines (time in seconds since program start, '#' starts a comment):
//   at 12.0 press A            tap a button (0.15 s)
//   at 14 hold DOWN 0.3        hold a button for 0.3 s
//   at 20 stick L 0 1 2.0      left stick x=0 y=1 (range -1..1) for 2 s (R = right stick)
//   at 21 trigger R 1 0.5      right trigger fully pressed for 0.5 s
//   at 25 shot shot.bmp        take a screenshot (relative paths are next to the script)
//   at 60 quit                 exit the program
//   at +2 press A              2 s after the previous line
// Buttons: A B X Y START BACK UP DOWN LEFT RIGHT LB RB LS RS
//
// Live pipe (--input-pipe <file>): lines appended to the file while the game runs are run at once
// ("press A", "stick L 0 1 2", "shot x.bmp") or "at +N ..." seconds from now.
// Buttons: A B X Y START BACK UP DOWN LEFT RIGHT LB RB LS RS GUIDE
//
// Step 9b keyboard / mouse (positions in 1280x720 units, they go through hid/kbm_input like real input):
//   at 30 key I [seconds]          press a key (SDL names: F, 1, Escape, Return, Left_Shift, Page_Up, F1 ...)
//   at 31 mouse 900 340            move the mouse
//   at 32 click 900 340 [L|R|M] [seconds]   press a mouse button there (default left, 0.08 s)
//   at 33 wheel 640 360 3          mouse wheel steps (negative = down)
//   at 34 type Some Name           text typed on the keyboard (name entry)
//   at 35 achieve 1                debug: unlock achievement 1 (toast / list test)
//   at 36 memdump file.bin         debug: guest memory snapshot (src/tools/input_scripts/memdiff.py)

namespace InputScript
{
    bool Load(const std::filesystem::path& path);
    bool OpenPipe(const std::filesystem::path& path);
    bool IsActive();

    // Seconds since program start (the script clock).
    double Now();

    // Adds the scripted (and keyboard) input for this moment to the pad state.
    void Apply(XAMINPUT_GAMEPAD& pad);

    // Called by the main loop: runs "shot" and "quit" events. Returns false to quit.
    bool Update();
}
