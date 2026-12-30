#pragma once

namespace hid
{
    enum class EInputDevice
    {
        Unknown,
        Keyboard,
        Mouse,
        Xbox,
        PlayStation
    };

    enum class EInputDeviceExplicit
    {
        Unknown,
        Xbox360,
        XboxOne,
        DualShock3,
        DualShock4,
        SwitchPro,
        Virtual,
        DualSense,
        Luna,
        Stadia,
        NvShield,
        SwitchJCLeft,
        SwitchJCRight,
        SwitchJCPair
    };

    extern EInputDevice g_inputDevice;
    extern EInputDevice g_inputDeviceController;
    extern EInputDeviceExplicit g_inputDeviceExplicit;

    extern uint16_t g_prohibitedButtons;
    extern bool g_isLeftStickProhibited;
    extern bool g_isRightStickProhibited;

    // noPhysicalPads (Step 10): headless / --input-script / --input-pipe test runs never open the PC's real
    // controllers at all (no input from them, no rumble - the author's DualSense used to vibrate during hidden tests).
    void Init(bool noPhysicalPads = false);
    bool PhysicalPadsDisabled();

    // Step 8: not an Xbox 360 button bit the game knows; PS / Guide button (opens the PC settings menu).
    inline constexpr uint16_t PAD_GUIDE = 0x0400;
    // Merged pad 0 state (physical + keyboard + test script) without the settings-menu filter.
    void GetRawPad(XAMINPUT_GAMEPAD& pad);

    uint32_t GetState(uint32_t dwUserIndex, XAMINPUT_STATE* pState);
    uint32_t SetState(uint32_t dwUserIndex, XAMINPUT_VIBRATION* pVibration);
    uint32_t GetCapabilities(uint32_t dwUserIndex, XAMINPUT_CAPABILITIES* pCaps);

    void SetProhibitedInputs(uint16_t wButtons = 0, bool leftStick = false, bool rightStick = false);
    bool IsInputAllowed();
    bool IsInputDeviceController();

    // Step 40: true while no physical controller is plugged in (never in test runs; TL_TEST_PAD_UNPLUG
    // "<from s>,<to s>" simulates it). The game then sees pad 0 as disconnected and our overlay asks for one.
    bool NoControllerConnected();

    // Issue #1: true if the pad last used looks like an Xbox-layout pad (what Button Icons = Auto shows).
    bool DetectedXboxPad();
}
