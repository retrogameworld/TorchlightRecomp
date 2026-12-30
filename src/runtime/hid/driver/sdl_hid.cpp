// From UnleashedRecomp hid/driver/sdl_hid.cpp. Removed: App/GameWindow/Sonic LED hooks.
#include <stdafx.h>
#include <SDL.h>
#include <user/config.h>
#include <hid/hid.h>
#include <hid/input_script.h>
#include <os/logger.h>
#include <kernel/xdm.h>
#include <ui/settings_menu.h>
#include <hid/kbm_input.h>
#include <gpu/video.h>

#define TRANSLATE_INPUT(S, X) SDL_GameControllerGetButton(controller, S) << FirstBitLow(X)
#define VIBRATION_TIMEOUT_MS 5000

class Controller
{
public:
    SDL_GameController* controller{};
    SDL_Joystick* joystick{};
    SDL_JoystickID id{ -1 };
    XAMINPUT_GAMEPAD state{};
    XAMINPUT_VIBRATION vibration{ 0, 0 };
    int index{};

    Controller() = default;

    explicit Controller(int index) : Controller(SDL_GameControllerOpen(index))
    {
        this->index = index;
    }

    Controller(SDL_GameController* controller) : controller(controller)
    {
        if (!controller)
            return;

        joystick = SDL_GameControllerGetJoystick(controller);
        id = SDL_JoystickInstanceID(joystick);
    }

    SDL_GameControllerType GetControllerType() const
    {
        return SDL_GameControllerGetType(controller);
    }

    hid::EInputDevice GetInputDevice() const
    {
        switch (GetControllerType())
        {
            case SDL_CONTROLLER_TYPE_PS3:
            case SDL_CONTROLLER_TYPE_PS4:
            case SDL_CONTROLLER_TYPE_PS5:
                return hid::EInputDevice::PlayStation;
            case SDL_CONTROLLER_TYPE_XBOX360:
            case SDL_CONTROLLER_TYPE_XBOXONE:
                return hid::EInputDevice::Xbox;
            default:
            {
                // Issue #1: some Xbox-layout pads (8BitDo, other XInput pads) come with no known type;
                // their name usually still says XInput / Xbox.
                std::string name = GetControllerName();
                for (auto& c : name) c = char(tolower(uint8_t(c)));
                if (name.find("xinput") != std::string::npos || name.find("xbox") != std::string::npos)
                    return hid::EInputDevice::Xbox;
                return hid::EInputDevice::Unknown;
            }
        }
    }

    const char* GetControllerName() const
    {
        auto result = SDL_GameControllerName(controller);

        if (!result)
            return "Unknown Device";

        return result;
    }

    void Close()
    {
        if (!controller)
            return;

        SDL_GameControllerClose(controller);

        controller = nullptr;
        joystick = nullptr;
        id = -1;
    }

    bool CanPoll()
    {
        return controller;
    }

    void PollAxis()
    {
        if (!CanPoll())
            return;

        auto& pad = state;

        pad.sThumbLX = SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_LEFTX);
        pad.sThumbLY = ~SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_LEFTY);

        pad.sThumbRX = SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_RIGHTX);
        pad.sThumbRY = ~SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_RIGHTY);

        pad.bLeftTrigger = SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT) >> 7;
        pad.bRightTrigger = SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) >> 7;
    }

    void Poll()
    {
        if (!CanPoll())
            return;

        auto& pad = state;

        pad.wButtons = 0;

        pad.wButtons |= TRANSLATE_INPUT(SDL_CONTROLLER_BUTTON_DPAD_UP, XAMINPUT_GAMEPAD_DPAD_UP);
        pad.wButtons |= TRANSLATE_INPUT(SDL_CONTROLLER_BUTTON_DPAD_DOWN, XAMINPUT_GAMEPAD_DPAD_DOWN);
        pad.wButtons |= TRANSLATE_INPUT(SDL_CONTROLLER_BUTTON_DPAD_LEFT, XAMINPUT_GAMEPAD_DPAD_LEFT);
        pad.wButtons |= TRANSLATE_INPUT(SDL_CONTROLLER_BUTTON_DPAD_RIGHT, XAMINPUT_GAMEPAD_DPAD_RIGHT);

        pad.wButtons |= TRANSLATE_INPUT(SDL_CONTROLLER_BUTTON_START, XAMINPUT_GAMEPAD_START);
        pad.wButtons |= TRANSLATE_INPUT(SDL_CONTROLLER_BUTTON_BACK, XAMINPUT_GAMEPAD_BACK);
        pad.wButtons |= TRANSLATE_INPUT(SDL_CONTROLLER_BUTTON_TOUCHPAD, XAMINPUT_GAMEPAD_BACK);

        pad.wButtons |= TRANSLATE_INPUT(SDL_CONTROLLER_BUTTON_LEFTSTICK, XAMINPUT_GAMEPAD_LEFT_THUMB);
        pad.wButtons |= TRANSLATE_INPUT(SDL_CONTROLLER_BUTTON_RIGHTSTICK, XAMINPUT_GAMEPAD_RIGHT_THUMB);

        pad.wButtons |= TRANSLATE_INPUT(SDL_CONTROLLER_BUTTON_LEFTSHOULDER, XAMINPUT_GAMEPAD_LEFT_SHOULDER);
        pad.wButtons |= TRANSLATE_INPUT(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, XAMINPUT_GAMEPAD_RIGHT_SHOULDER);

        pad.wButtons |= TRANSLATE_INPUT(SDL_CONTROLLER_BUTTON_A, XAMINPUT_GAMEPAD_A);
        pad.wButtons |= TRANSLATE_INPUT(SDL_CONTROLLER_BUTTON_B, XAMINPUT_GAMEPAD_B);
        pad.wButtons |= TRANSLATE_INPUT(SDL_CONTROLLER_BUTTON_X, XAMINPUT_GAMEPAD_X);
        pad.wButtons |= TRANSLATE_INPUT(SDL_CONTROLLER_BUTTON_Y, XAMINPUT_GAMEPAD_Y);

        // Step 8: PS / Guide button opens our PC settings menu (never reaches the game).
        if (SDL_GameControllerGetButton(controller, SDL_CONTROLLER_BUTTON_GUIDE))
            pad.wButtons |= hid::PAD_GUIDE;
    }

    void SetVibration(const XAMINPUT_VIBRATION& vibration)
    {
        if (!CanPoll())
            return;

        this->vibration = vibration;

        SDL_GameControllerRumble(controller, vibration.wLeftMotorSpeed, vibration.wRightMotorSpeed, VIBRATION_TIMEOUT_MS);
    }

    void SetLED(const uint8_t r, const uint8_t g, const uint8_t b) const
    {
        SDL_GameControllerSetLED(controller, r, g, b);
    }
};

std::array<Controller, 4> g_controllers;
Controller* g_activeController;

inline Controller* EnsureController(uint32_t dwUserIndex)
{
    if (!g_controllers[dwUserIndex].controller)
        return nullptr;

    return &g_controllers[dwUserIndex];
}

inline size_t FindFreeController()
{
    for (size_t i = 0; i < g_controllers.size(); i++)
    {
        if (!g_controllers[i].controller)
            return i;
    }

    return -1;
}

inline Controller* FindController(int which)
{
    for (auto& controller : g_controllers)
    {
        if (controller.id == which)
            return &controller;
    }

    return nullptr;
}

static bool g_detectedXbox = false;

bool hid::DetectedXboxPad()
{
    return g_detectedXbox;
}

static void SetControllerInputDevice(Controller* controller)
{
    g_activeController = controller;

    hid::g_inputDevice = controller->GetInputDevice();
    hid::g_inputDeviceController = hid::g_inputDevice;
    g_detectedXbox = hid::g_inputDevice == hid::EInputDevice::Xbox;

    // Step 34: the button pictures follow the pad in use: Xbox pads get Xbox icons, every other
    // pad PlayStation icons. Texts with button names follow the pad that was used when the game started.
    // Issue #1: PC Settings -> Button Icons = PlayStation / Xbox keeps that style whatever pad is used.
    const auto style = hid::g_inputDevice == hid::EInputDevice::Xbox ? Config::ButtonStyle::Xbox : Config::ButtonStyle::PlayStation;
    if (Config::ApplyButtonIcons(style))
    {
        LOGFN("[hid] {} pad in use (type {}): {} button icons", controller->GetControllerName(), int(controller->GetControllerType()),
            Config::Buttons == Config::ButtonStyle::Xbox ? "Xbox" : "PlayStation");
        if (Video::IsCreated())
            Video::ReloadButtonGlyphs();
    }

    auto controllerType = (hid::EInputDeviceExplicit)controller->GetControllerType();
    auto controllerName = controller->GetControllerName();

    // Only proceed if the controller type changes.
    if (hid::g_inputDeviceExplicit != controllerType)
    {
        hid::g_inputDeviceExplicit = controllerType;

        if (controllerType == hid::EInputDeviceExplicit::Unknown)
        {
            LOGFN("Detected controller: {} (Unknown Controller Type)", controllerName);
        }
        else
        {
            LOGFN("Detected controller: {}", controllerName);
        }
    }
}

static void SetControllerTimeOfDayLED(Controller& controller, bool isNight)
{
    auto r = isNight ? 22 : 0;
    auto g = isNight ? 0 : 37;
    auto b = isNight ? 101 : 184;

    controller.SetLED(r, g, b);
}

static std::atomic<bool> g_testUnplugged{ false };
static bool g_noPhysicalPadsFlag = false;

bool hid::NoControllerConnected()
{
    if (g_testUnplugged)
        return true;
    if (g_noPhysicalPadsFlag || InputScript::IsActive() || Config::KeyboardMouse)
        return false;
    for (auto& c : g_controllers)
        if (c.controller)
            return false;
    return true;
}

int HID_OnSDLEvent(void*, SDL_Event* event)
{
    KbmInput::OnSDLEvent(*event); // Step 9b: keyboard / mouse play, text entry, key capture

    switch (event->type)
    {
        case SDL_CONTROLLERDEVICEADDED:
        {
            const auto freeIndex = FindFreeController();

            if (freeIndex != -1)
            {
                auto controller = Controller(event->cdevice.which);

                g_controllers[freeIndex] = controller;

                if (!g_activeController)
                    SetControllerInputDevice(&g_controllers[freeIndex]);
            }

            break;
        }

        case SDL_CONTROLLERDEVICEREMOVED:
        {
            auto* controller = FindController(event->cdevice.which);

            if (controller)
                controller->Close();

            break;
        }

        case SDL_CONTROLLERBUTTONDOWN:
        case SDL_CONTROLLERBUTTONUP:
        case SDL_CONTROLLERAXISMOTION:
        case SDL_CONTROLLERTOUCHPADDOWN:
        {
            auto* controller = FindController(event->cdevice.which);

            if (!controller)
                break;

            // Step 9b: a pad only counts (and only switches the button pictures back) while it reaches the game
            const bool counts = !InputScript::IsActive() && hid::IsInputAllowed();
            if (event->type == SDL_CONTROLLERAXISMOTION)
            {
                if (abs(event->caxis.value) > 8000)
                {
                    if (counts) { SDL_ShowCursor(SDL_DISABLE); KbmInput::NoteControllerUsed(); }
                    SetControllerInputDevice(controller);
                }

                controller->PollAxis();
            }
            else
            {
                if (counts) { SDL_ShowCursor(SDL_DISABLE); KbmInput::NoteControllerUsed(); }
                SetControllerInputDevice(controller);

                controller->Poll();
            }

            break;
        }

        case SDL_KEYDOWN:
        case SDL_KEYUP:
            hid::g_inputDevice = hid::EInputDevice::Keyboard;
            break;

        case SDL_MOUSEMOTION:
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP:
        {
            // Step 13: controller only - no mouse cursor
            SDL_ShowCursor(Config::KeyboardMouse ? SDL_ENABLE : SDL_DISABLE);
            if (!Config::KeyboardMouse)
                break;

            hid::g_inputDevice = hid::EInputDevice::Mouse;

            break;
        }

        case SDL_WINDOWEVENT:
        {
            if (event->window.event == SDL_WINDOWEVENT_FOCUS_LOST)
            {
                // Stop vibrating controllers on focus lost.
                for (auto& controller : g_controllers)
                    controller.SetVibration({ 0, 0 });
            }

            break;
        }

    }

    return 0;
}

static bool g_noPhysicalPads = false;

bool hid::PhysicalPadsDisabled()
{
    return g_noPhysicalPads;
}

void hid::Init(bool noPhysicalPads)
{
    g_noPhysicalPads = noPhysicalPads;
    g_noPhysicalPadsFlag = noPhysicalPads;
    if (const char* s = getenv("TL_TEST_PAD_UNPLUG"); s && *s)
    {
        // test: no controller from <a> s to <b> s after start
        int a = 0, b = 0;
        sscanf(s, "%d,%d", &a, &b);
        std::thread([a, b]
        {
            std::this_thread::sleep_for(std::chrono::seconds(a));
            LOGN("[hid] test: controller unplugged");
            g_testUnplugged = true;
            if (b > a)
            {
                std::this_thread::sleep_for(std::chrono::seconds(b - a));
                LOGN("[hid] test: controller plugged in again");
                g_testUnplugged = false;
            }
        }).detach();
    }
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_GAMECUBE, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS3, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4_RUMBLE, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_PLAYER_LED, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_RUMBLE, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_WII, "1");
    SDL_SetHint(SDL_HINT_XINPUT_ENABLED, "1");
    
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0"); // Uses Button Labels. This hint is disabled for Nintendo Controllers.

    SDL_InitSubSystem(SDL_INIT_EVENTS);
    SDL_AddEventWatch(HID_OnSDLEvent, nullptr);

    if (noPhysicalPads)
        LOGFN("[hid] test run (headless / script / pipe): physical controllers are not opened (no input, no vibration)");
    else
        SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);

    // Step 34: the pads already plugged in are opened now, so the button style is known before the game
    // texts are written (PcOverrides::Apply). TL_TEST_PAD=xbox: Xbox icons in test runs.
    if (!noPhysicalPads)
        SDL_PumpEvents();
    if (const char* t = getenv("TL_TEST_PAD"); t && std::string_view(t) == "xbox")
        g_detectedXbox = true;
    Config::ApplyButtonIcons(g_detectedXbox ? Config::ButtonStyle::Xbox : Config::ButtonStyle::PlayStation); // a forced Button Icons setting wins over the detected pad
    LOGFN("[hid] button icons at start: {} (setting: {})", Config::Buttons == Config::ButtonStyle::Xbox ? "Xbox" : "PlayStation",
        Config::ButtonIconModeText(Config::ButtonIcons));
    if (const char* s = getenv("TL_TEST_PAD_SWITCH"); s && atoi(s) > 0)
    {
        // test: switch the icon style after N seconds, as if a pad of the other kind was picked up
        std::thread([n = atoi(s)]
        {
            std::this_thread::sleep_for(std::chrono::seconds(n));
            Config::Buttons = Config::Buttons == Config::ButtonStyle::Xbox ? Config::ButtonStyle::PlayStation : Config::ButtonStyle::Xbox;
            LOGN("[hid] test: button icon style switched");
            Video::ReloadButtonGlyphs();
        }).detach();
    }

    KbmInput::LoadBindings(); // Step 9b: <user>/controls.txt
}

// Pad 0 as the player is holding it right now: physical pad (focused window only, never during
// --input-script/--input-pipe tests) + keyboard + script, including hid::PAD_GUIDE.
void hid::GetRawPad(XAMINPUT_GAMEPAD& pad)
{
    memset(&pad, 0, sizeof(pad));
    const bool physicalAllowed = !InputScript::IsActive() && hid::IsInputAllowed();
    if (g_activeController && physicalAllowed)
    {
        g_activeController->Poll();
        g_activeController->PollAxis();
        pad = g_activeController->state;
    }
    InputScript::Apply(pad);
}

uint32_t hid::GetState(uint32_t dwUserIndex, XAMINPUT_STATE* pState)
{
    static uint32_t packet;

    if (!pState)
        return ERROR_BAD_ARGUMENTS;

    memset(pState, 0, sizeof(*pState));

    pState->dwPacketNumber = packet++;

    // Torchlight: pad 0 is always reported as connected (physical pad + keyboard + --input-script
    // merged), so the game never shows "connect a controller" and can be driven by tests.
    if (dwUserIndex != 0)
        return ERROR_DEVICE_NOT_CONNECTED;
    // Step 40: ... except when the player unplugged every controller (the game pauses itself)
    if (NoControllerConnected())
        return ERROR_DEVICE_NOT_CONNECTED;

    // A physical pad only counts while our window has focus (background_input = true overrides) and
    // never during an --input-script/--input-pipe test: SDL sees every controller on the PC, so
    // presses meant for another program (or another game being tested) used to reach this game.
    hid::GetRawPad(pState->Gamepad);

    // Step 8: the PC settings menu owns the input while it is open (and until everything is released
    // after it closed, so the button that closed it does not also act in the game).
    SettingsMenu::FilterGamePad(pState->Gamepad);
    pState->Gamepad.wButtons &= ~hid::PAD_GUIDE;

    return ERROR_SUCCESS;
}

uint32_t hid::SetState(uint32_t dwUserIndex, XAMINPUT_VIBRATION* pVibration)
{
    if (!pVibration)
        return ERROR_BAD_ARGUMENTS;

    if (dwUserIndex != 0)
        return ERROR_DEVICE_NOT_CONNECTED;

    // Step 10: never rumble in test runs, while the window is not focused, or with Vibration off.
    if (g_noPhysicalPads || !Config::Vibration || SDL_GetKeyboardFocus() == nullptr || InputScript::IsActive())
    {
        if (g_activeController && (g_activeController->vibration.wLeftMotorSpeed || g_activeController->vibration.wRightMotorSpeed))
            g_activeController->SetVibration({ 0, 0 });
        return ERROR_SUCCESS;
    }

    if (g_activeController)
        g_activeController->SetVibration(*pVibration);

    return ERROR_SUCCESS;
}

uint32_t hid::GetCapabilities(uint32_t dwUserIndex, XAMINPUT_CAPABILITIES* pCaps)
{
    if (!pCaps)
        return ERROR_BAD_ARGUMENTS;

    if (dwUserIndex != 0)
        return ERROR_DEVICE_NOT_CONNECTED;

    memset(pCaps, 0, sizeof(*pCaps));

    pCaps->Type = XAMINPUT_DEVTYPE_GAMEPAD;
    pCaps->SubType = XAMINPUT_DEVSUBTYPE_GAMEPAD; // TODO: other types?
    pCaps->Flags = 0;
    // Capabilities report which buttons/axes exist (all of them), not the current state.
    pCaps->Gamepad.wButtons = 0xF3FF;
    pCaps->Gamepad.bLeftTrigger = 0xFF;
    pCaps->Gamepad.bRightTrigger = 0xFF;
    pCaps->Gamepad.sThumbLX = pCaps->Gamepad.sThumbLY = pCaps->Gamepad.sThumbRX = pCaps->Gamepad.sThumbRY = int16_t(0xFFC0);
    pCaps->Vibration = { 0xFFFF, 0xFFFF };

    return ERROR_SUCCESS;
}
