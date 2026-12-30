#pragma once

// Host graphics: SDL2 window + plume (Vulkan) device, and the replacement of Torchlight's
// statically linked Xbox 360 Direct3D layer (UnleashedRecomp-style GUEST_FUNCTION hooks).
// The guest never touches the Xenos ring buffer, fences or interrupts: CreateDevice returns a
// host-owned device, resources are host objects living in guest memory, and draws are recorded
// into a plume command list that is submitted when the game calls Swap/Present.
// Hooked addresses and their meaning: see the list at the end of video.cpp and
// work/d3d_research/d3d_functions.md.

namespace Video
{
    // Creates the SDL window (hidden unless --window) and the Vulkan device/swapchain.
    bool CreateHostDevice(const char* sdlVideoDriver = nullptr);
    bool IsCreated();
    // Alt+Enter: fullscreen (borderless, or exclusive when that is the display mode) <-> window (main thread).
    void ToggleFullscreen();
    void PumpEvents();
    void Shutdown();

    // Frames presented by the guest (Swap/Present hooks).
    uint64_t GetPresentedFrameCount();
    // Writes the next presented frame to a .bmp file (test screenshots, no window capture needed).
    void RequestScreenshot(const std::filesystem::path& path);

    // Debugging (input pipe commands "drawlog", "skip <hash>", "unskip"): log every draw of the
    // next frame; skip draws whose vertex or pixel shader hash matches.
    void RequestDrawLog();
    void SetSkipShader(uint64_t hash, bool skip);
    void ClearSkipShaders();

    // Step 8 - PC settings menu support.
    struct DisplayInfo
    {
        uint32_t renderWidth = 1280, renderHeight = 720;   // current host render resolution
        float scaleX = 1.0f, scaleY = 1.0f;                // host pixels per game pixel (game = 1280x720)
        uint32_t outputWidth = 0, outputHeight = 0;        // swap chain (window client area, physical pixels)
        uint32_t desktopWidth = 1920, desktopHeight = 1080; // current monitor's desktop mode
        uint32_t desktopRefresh = 60;
        std::vector<uint32_t> refreshRates;                // refresh rates the monitor offers (exclusive fullscreen)
        bool windowShown = true;                           // false in --headless runs
        double fps = 0;                                    // measured frame rate
    };
    DisplayInfo GetDisplayInfo();
    // The render scale that the current settings ask for (Auto / Native / Fixed / Custom).
    void GetTargetScale(float& scaleX, float& scaleY);
    // Window mode / exclusive mode / refresh rate changed: applied by ApplyPendingDisplayMode on the
    // main thread (called from main's event loop).
    void RequestDisplayModeChange();
    void ApplyPendingDisplayMode();
    // button_style changed: repaint the controller glyph atlases now (render thread, under the video lock).
    void ReloadButtonGlyphs();
    // Step 22: start decoding the AI-upscaled UI textures (<user>/hires) on worker threads.
    void PrefetchHiresTextures();
}
