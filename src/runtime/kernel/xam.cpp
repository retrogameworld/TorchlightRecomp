#include <stdafx.h>
#include "xam.h"
#include "xdm.h"
#include "function.h"
#include "import_log.h"
#include "kernel_objects.h"
#include "xstatus.h"
#include "xex_loader.h"
#include <hid/hid.h>
#include <hid/input_script.h>
#include <deque>
#include <cpu/guest_thread.h>
#include "xxHashMap.h"
#include <user/paths.h>
#include <user/config.h>
#include <os/logger.h>
#include <gpu/video.h>
#include <hid/kbm_input.h>
#include <ui/text_entry.h>
#include <ui/achievements.h>

// XAM (xam.xex) imports. Listener/notification, content roots, message box and input code
// are from UnleashedRecomp kernel/xam.cpp; the rest is new for Torchlight's import list.
// Content (saves) lives in <user>/save/<content name>/.

uint32_t RtlImageXexHeaderField(uint32_t headerBase, uint32_t key);

static constexpr uint64_t PLAYER_XUID = 0xE000000000BABE01ull; // offline profile
static constexpr const char* PLAYER_NAME = "Player";

// ---------------------------------------------------------------------------------------
// Overlapped helpers

static uint32_t CompleteOverlapped(XXOVERLAPPED* overlapped, uint32_t result, uint32_t length = 0)
{
    if (!overlapped)
        return result;

    overlapped->Error = result;
    overlapped->Length = length;
    overlapped->dwExtendedError = 0;

    if (overlapped->hEvent)
    {
        if (auto* ev = dynamic_cast<Event*>(ResolveWaitable(overlapped->hEvent)))
            ev->Set();
    }

    return X_ERROR_IO_PENDING;
}

static std::string WideToAscii(const be<uint16_t>* s)
{
    std::string r;
    if (!s)
        return r;
    while (s->get())
    {
        uint16_t c = (s++)->get();
        r.push_back(c < 128 ? char(c) : '?');
    }
    return r;
}

// ---------------------------------------------------------------------------------------
// Notifications (UnleashedRecomp)

struct XamListener : KernelObject
{
    uint64_t areas{};
    std::mutex mutex;
    std::vector<std::tuple<uint32_t, uint32_t>> notifications;

    XamListener();
    ~XamListener();
};

static std::mutex g_listenerMutex;
static std::unordered_set<XamListener*> g_listeners;

XamListener::XamListener()
{
    std::lock_guard lock(g_listenerMutex);
    g_listeners.insert(this);
}

XamListener::~XamListener()
{
    std::lock_guard lock(g_listenerMutex);
    g_listeners.erase(this);
}

uint32_t XamNotifyCreateListener(uint64_t qwAreas)
{
    auto* listener = CreateKernelObject<XamListener>();
    listener->areas = qwAreas;

    // A signed-in profile and a storage device are present from the start.
    listener->notifications.emplace_back(0x0000000A, 1); // XN_SYS_SIGNINCHANGED
    listener->notifications.emplace_back(0x0000000B, 0); // XN_SYS_STORAGEDEVICESCHANGED

    return GetKernelHandle(listener);
}

void XamNotifyEnqueueEvent(uint32_t dwId, uint32_t dwParam)
{
    std::lock_guard lock(g_listenerMutex);
    for (const auto& listener : g_listeners)
    {
        if (((1ull << MSG_AREA(dwId)) & listener->areas) == 0)
            continue;

        std::lock_guard l(listener->mutex);
        listener->notifications.emplace_back(dwId, dwParam);
    }
}

uint32_t XNotifyGetNext(uint32_t hNotification, uint32_t dwMsgFilter, be<uint32_t>* pdwId, be<uint32_t>* pParam)
{
    if (!IsKernelObject(hNotification))
        return false;

    auto* listener = dynamic_cast<XamListener*>(GetKernelObject(hNotification));
    if (!listener)
        return false;

    std::lock_guard lock(listener->mutex);
    for (size_t i = 0; i < listener->notifications.size(); i++)
    {
        auto [id, param] = listener->notifications[i];
        if (dwMsgFilter && id != dwMsgFilter)
            continue;

        if (pdwId) *pdwId = id;
        if (pParam) *pParam = param;
        listener->notifications.erase(listener->notifications.begin() + i);
        return true;
    }

    return false;
}

// ---------------------------------------------------------------------------------------
// Content roots (UnleashedRecomp) and content

static std::mutex g_rootMutex;
static xxHashMap<std::string> g_rootMap;

static std::string LowerRoot(std::string_view root)
{
    std::string r(root);
    for (auto& c : r) c = char(tolower(uint8_t(c)));
    while (!r.empty() && r.back() == ':') r.pop_back();
    return r;
}

std::string_view XamGetRootPath(const std::string_view& root)
{
    std::lock_guard lock(g_rootMutex);
    const auto result = g_rootMap.find(StringHash(LowerRoot(root)));
    if (result == g_rootMap.end())
        return "";
    return result->second;
}

void XamRootCreate(const std::string_view& root, const std::string_view& path)
{
    std::lock_guard lock(g_rootMutex);
    g_rootMap[StringHash(LowerRoot(root))] = std::string(path);
}

static void XamRootDelete(const std::string_view& root)
{
    std::lock_guard lock(g_rootMutex);
    g_rootMap.erase(StringHash(LowerRoot(root)));
}

static std::filesystem::path ContentPath(const XCONTENT_DATA* data)
{
    std::string name(data->szFileName, strnlen(data->szFileName, sizeof(data->szFileName)));
    if (name.empty())
        name = "unnamed";
    for (auto& c : name)
        if (c == '/' || c == '\\' || c == ':') c = '_';

    auto base = data->dwContentType == XCONTENTTYPE_SAVEDATA ? GetSavePath() : GetUserPath() / fmt::format("content_{:08X}", data->dwContentType.get());
    return base / std::filesystem::path(std::u8string_view((const char8_t*)name.c_str()));
}

uint32_t XamContentCreateEx(uint32_t dwUserIndex, const char* szRootName, const XCONTENT_DATA* pContentData,
    uint32_t dwContentFlags, be<uint32_t>* pdwDisposition, be<uint32_t>* pdwLicenseMask,
    uint32_t dwFileCacheSize, uint64_t uliContentSize, XXOVERLAPPED* pOverlapped)
{
    auto path = ContentPath(pContentData);
    std::error_code ec;
    const bool exists = std::filesystem::is_directory(path, ec);
    const uint32_t mode = dwContentFlags & 0xF;
    uint32_t result = X_ERROR_SUCCESS;
    uint32_t disposition = exists ? XCONTENT_EXISTING : XCONTENT_NEW;

    if (exists && mode == 1) // CREATE_NEW
        result = 183; // ERROR_ALREADY_EXISTS
    else if (!exists && (mode == 3 || mode == 5)) // OPEN_EXISTING / TRUNCATE_EXISTING
        result = X_ERROR_PATH_NOT_FOUND;
    else
    {
        if (!exists)
            std::filesystem::create_directories(path, ec);
        XamRootCreate(szRootName, (const char*)path.u8string().c_str());
    }

    LOGFN("XamContentCreateEx(root \"{}\", type {}, name \"{}\", mode {}) -> {} ({})", szRootName, pContentData->dwContentType.get(),
        std::string(pContentData->szFileName, strnlen(pContentData->szFileName, sizeof(pContentData->szFileName))), mode,
        result, (const char*)path.u8string().c_str());

    if (pdwDisposition)
        *pdwDisposition = disposition;
    if (pdwLicenseMask)
        *pdwLicenseMask = 0xFFFFFFFF;

    return CompleteOverlapped(pOverlapped, result);
}

uint32_t XamContentClose(const char* szRootName, XXOVERLAPPED* pOverlapped)
{
    XamRootDelete(szRootName);
    return CompleteOverlapped(pOverlapped, X_ERROR_SUCCESS);
}

uint32_t XamContentFlush(const char* szRootName, XXOVERLAPPED* pOverlapped)
{
    return CompleteOverlapped(pOverlapped, X_ERROR_SUCCESS);
}

uint32_t XamContentDelete(uint32_t userIndex, const XCONTENT_DATA* pContentData, XXOVERLAPPED* pOverlapped)
{
    LOGFN_WARNING("XamContentDelete(\"{}\") - not deleting anything (saves are kept)", std::string(pContentData->szFileName, strnlen(pContentData->szFileName, sizeof(pContentData->szFileName))));
    return CompleteOverlapped(pOverlapped, X_ERROR_SUCCESS);
}

uint32_t XamContentGetCreator(uint32_t userIndex, const XCONTENT_DATA* contentData, be<uint32_t>* isCreator, be<uint64_t>* xuid, XXOVERLAPPED* overlapped)
{
    if (isCreator)
        *isCreator = true;
    if (xuid)
        *xuid = PLAYER_XUID;
    return CompleteOverlapped(overlapped, X_ERROR_SUCCESS);
}

uint32_t XamContentGetLicenseMask(be<uint32_t>* mask, XXOVERLAPPED* overlapped)
{
    if (mask)
        *mask = 0xFFFFFFFF; // full game, not the trial
    return CompleteOverlapped(overlapped, X_ERROR_SUCCESS);
}

// ---------------------------------------------------------------------------------------
// Enumerators

struct XamEnumerator : KernelObject
{
    std::vector<uint8_t> items;
    size_t itemSize = 0;
    size_t count = 0;
    size_t position = 0;
    size_t perCall = 1;
    std::vector<uint8_t> extra; // XamCreateEnumeratorHandle private data (guest memory below)
    uint32_t extraGuest = 0;

    ~XamEnumerator() override
    {
        if (extraGuest)
            g_userHeap.Free(g_memory.Translate(extraGuest));
    }
};

uint32_t XamContentCreateEnumerator(uint32_t dwUserIndex, uint32_t DeviceID, uint32_t dwContentType,
    uint32_t dwContentFlags, uint32_t cItem, be<uint32_t>* pcbBuffer, be<uint32_t>* phEnum)
{
    auto* e = CreateKernelObject<XamEnumerator>();
    e->itemSize = sizeof(XCONTENT_DATA);
    e->perCall = std::max<uint32_t>(cItem, 1);

    std::filesystem::path base = dwContentType == XCONTENTTYPE_SAVEDATA ? GetSavePath() : GetUserPath() / fmt::format("content_{:08X}", dwContentType);
    std::error_code ec;
    for (auto& entry : std::filesystem::directory_iterator(base, ec))
    {
        if (!entry.is_directory(ec))
            continue;
        XCONTENT_DATA data{};
        data.DeviceID = 1;
        data.dwContentType = dwContentType;
        auto name = entry.path().filename().u8string();
        strncpy(data.szFileName, (const char*)name.c_str(), sizeof(data.szFileName) - 1);
        for (size_t i = 0; i < name.size() && i < XCONTENT_MAX_DISPLAYNAME - 1; i++)
            data.szDisplayName[i] = uint8_t(name[i]);
        auto* p = (uint8_t*)&data;
        e->items.insert(e->items.end(), p, p + sizeof(data));
        e->count++;
    }

    LOGFN("XamContentCreateEnumerator(type {}) -> {} items", dwContentType, e->count);

    if (pcbBuffer)
        *pcbBuffer = uint32_t(sizeof(XCONTENT_DATA) * e->perCall);
    *phEnum = GetKernelHandle(e);
    return X_ERROR_SUCCESS;
}

uint32_t XamCreateEnumeratorHandle(uint32_t userIndex, uint32_t appId, uint32_t openMessage, uint32_t closeMessage,
    uint32_t extraSize, uint32_t itemCount, uint32_t flags, be<uint32_t>* handle)
{
    auto* e = CreateKernelObject<XamEnumerator>();
    if (extraSize)
    {
        void* p = g_userHeap.Alloc(extraSize);
        memset(p, 0, extraSize);
        e->extraGuest = g_memory.MapVirtual(p);
    }
    *handle = GetKernelHandle(e);
    return X_ERROR_SUCCESS;
}

uint32_t XamGetPrivateEnumStructureFromHandle(uint32_t handle, be<uint32_t>* out)
{
    if (!IsKernelObject(handle))
        return X_STATUS_INVALID_HANDLE;
    auto* e = dynamic_cast<XamEnumerator*>(GetKernelObject(handle));
    if (!e)
        return X_STATUS_INVALID_HANDLE;
    *out = e->extraGuest;
    return X_STATUS_SUCCESS;
}

uint32_t XamEnumerate(uint32_t hEnum, uint32_t dwFlags, void* pvBuffer, uint32_t cbBuffer, be<uint32_t>* pcItemsReturned, XXOVERLAPPED* pOverlapped)
{
    if (!IsKernelObject(hEnum))
        return X_ERROR_INVALID_PARAMETER;

    auto* e = dynamic_cast<XamEnumerator*>(GetKernelObject(hEnum));
    if (!e)
        return X_ERROR_INVALID_PARAMETER;

    size_t returned = 0;
    while (returned < e->perCall && e->position < e->count && (returned + 1) * e->itemSize <= cbBuffer)
    {
        memcpy((uint8_t*)pvBuffer + returned * e->itemSize, e->items.data() + e->position * e->itemSize, e->itemSize);
        e->position++;
        returned++;
    }

    if (pcItemsReturned)
        *pcItemsReturned = uint32_t(returned);

    uint32_t result = returned ? X_ERROR_SUCCESS : X_ERROR_NO_MORE_FILES;
    return CompleteOverlapped(pOverlapped, result, uint32_t(returned));
}

uint32_t XamUserCreateStatsEnumerator(uint32_t titleId, uint32_t userIndex, uint32_t xuidCount, void* xuids,
    uint32_t statSpecCount, void* statSpecs, be<uint32_t>* pcbBuffer, be<uint32_t>* phEnum)
{
    auto* e = CreateKernelObject<XamEnumerator>();
    e->itemSize = 1;
    if (pcbBuffer)
        *pcbBuffer = 0;
    if (phEnum)
        *phEnum = GetKernelHandle(e);
    return X_ERROR_SUCCESS;
}

// ---------------------------------------------------------------------------------------
// Users / profiles

uint32_t XamUserGetSigninState(uint32_t userIndex)
{
    return userIndex == 0 ? 1 : 0; // signed in locally
}

uint32_t XamUserGetSigninInfo(uint32_t userIndex, uint32_t flags, XUSER_SIGNIN_INFO* info)
{
    if (userIndex == 0)
    {
        memset(info, 0, sizeof(*info));
        info->xuid = PLAYER_XUID;
        info->SigninState = 1;
        strcpy(info->Name, PLAYER_NAME);
        return X_ERROR_SUCCESS;
    }

    return X_ERROR_NO_SUCH_USER;
}

uint32_t XamUserGetXUID(uint32_t userIndex, uint32_t type, be<uint64_t>* xuid)
{
    if (userIndex != 0)
        return X_ERROR_NO_SUCH_USER;
    if (xuid)
        *xuid = PLAYER_XUID;
    return X_ERROR_SUCCESS;
}

uint32_t XamUserGetDeviceContext(uint32_t userIndex, uint32_t unk, be<uint32_t>* context)
{
    if (context)
        *context = 0;
    return userIndex == 0 ? X_ERROR_SUCCESS : X_ERROR_NO_SUCH_USER;
}

uint32_t XamWriteGamerTile(uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, XXOVERLAPPED* overlapped)
{
    return CompleteOverlapped(overlapped, X_ERROR_SUCCESS);
}

// ---------------------------------------------------------------------------------------
// System UI. Nothing is drawn; each call logs and completes immediately.

uint32_t XamShowMessageBoxUI(uint32_t dwUserIndex, be<uint16_t>* wszTitle, be<uint16_t>* wszText, uint32_t cButtons,
    xpointer<be<uint16_t>>* pwszButtons, uint32_t dwFocusButton, uint32_t dwFlags, be<uint32_t>* pResult, XXOVERLAPPED* pOverlapped)
{
    std::string buttons;
    for (uint32_t i = 0; i < cButtons; i++)
        buttons += (i ? " | " : "") + WideToAscii(pwszButtons[i].get());

    LOGFN_WARNING("XamShowMessageBoxUI: \"{}\" / \"{}\" [{}] -> button {}", WideToAscii(wszTitle), WideToAscii(wszText), buttons, dwFocusButton);

    if (pResult)
        *pResult = dwFocusButton;

    XamNotifyEnqueueEvent(9, 1);
    XamNotifyEnqueueEvent(9, 0);
    return CompleteOverlapped(pOverlapped, X_ERROR_SUCCESS);
}

uint32_t XamShowMessageBoxUIEx(uint32_t dwUserIndex, be<uint16_t>* wszTitle, be<uint16_t>* wszText, uint32_t cButtons,
    xpointer<be<uint16_t>>* pwszButtons, uint32_t dwFocusButton, uint32_t dwFlags, uint32_t unknown, be<uint32_t>* pResult, XXOVERLAPPED* pOverlapped)
{
    return XamShowMessageBoxUI(dwUserIndex, wszTitle, wszText, cButtons, pwszButtons, dwFocusButton, dwFlags, pResult, pOverlapped);
}

static thread_local uint32_t g_deviceSelectorCaller = 0;

uint32_t XamShowDeviceSelectorUI(uint32_t userIndex, uint32_t contentType, uint32_t contentFlags, uint64_t totalRequested,
    be<uint32_t>* deviceId, XXOVERLAPPED* overlapped)
{
    static std::atomic<uint32_t> s_calls;
    static std::atomic<uint32_t> s_firstCaller;
    const uint32_t call = ++s_calls;
    const uint32_t caller = g_deviceSelectorCaller;
    if (call == 1)
        s_firstCaller = caller;
    LOGFN("XamShowDeviceSelectorUI(user {}, content type 0x{:X}, flags 0x{:X}, call {}, stack 0x{:08X}, device id at 0x{:08X}) -> device 1 (hard drive)",
        userIndex, contentType, contentFlags, call, caller, deviceId ? g_memory.MapVirtual(deviceId) : 0);
    if (deviceId)
        *deviceId = 1;
    XamNotifyEnqueueEvent(9, 1);

    // (Step 8: the Options button "Set Storage Device" - now "PC Settings" - no longer gets here: its
    // click is caught in ui/settings_menu.cpp and opens our PC settings menu instead.)
    XamNotifyEnqueueEvent(9, 0);
    return CompleteOverlapped(overlapped, X_ERROR_SUCCESS);
}

uint32_t XamShowSigninUI(uint32_t paneCount, uint32_t flags)
{
    LOGFN("XamShowSigninUI -> profile \"{}\" already signed in", PLAYER_NAME);
    XamNotifyEnqueueEvent(9, 1);
    XamNotifyEnqueueEvent(9, 0);
    XamNotifyEnqueueEvent(0x0000000A, 1); // XN_SYS_SIGNINCHANGED
    return X_ERROR_SUCCESS;
}

uint32_t XamShowKeyboardUI(uint32_t userIndex, uint32_t flags, be<uint16_t>* defaultText, be<uint16_t>* title, be<uint16_t>* description,
    be<uint16_t>* buffer, uint32_t bufferLength, XXOVERLAPPED* overlapped)
{
    std::string titleLower = WideToAscii(title);
    for (auto& c : titleLower) c = char(tolower(uint8_t(c)));
    const std::string& configText = titleLower.find("pet") != std::string::npos ? Config::PetName : Config::PlayerName;

    // Step 9b: our on-screen text entry (ui/text_entry.cpp), completed asynchronously through the
    // XOVERLAPPED like the real system keyboard. Test scripts with player_name / pet_name set keep the
    // old instant answer below (so older scripts still work).
    if (overlapped && buffer && bufferLength > 1 && !(InputScript::IsActive() && !configText.empty()))
    {
        auto wide = [](be<uint16_t>* s)
        {
            std::u16string r;
            for (uint32_t i = 0; s && s[i].get() && i < 4096; i++) r += char16_t(s[i].get());
            return r;
        };
        std::u16string def = wide(defaultText);
        if (!configText.empty())
        {
            def.clear();
            for (size_t i = 0; i < configText.size();)
            {
                uint32_t c = uint8_t(configText[i]);
                int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
                c &= extra ? (0x3F >> extra) : 0x7F;
                for (int k = 1; k <= extra && i + k < configText.size(); k++) c = (c << 6) | (uint8_t(configText[i + k]) & 0x3F);
                i += 1 + extra;
                if (c < 0x10000) def += char16_t(c);
            }
        }
        overlapped->Error = X_ERROR_IO_PENDING;
        overlapped->Length = 0;
        const bool started = TextEntry::Begin(wide(title), wide(description), def, bufferLength - 1,
            [buffer, bufferLength, overlapped](bool ok, const std::u16string& text)
            {
                uint32_t i = 0;
                for (; i + 1 < bufferLength && i < text.size(); i++) buffer[i] = uint16_t(text[i]);
                buffer[i] = 0;
                XamNotifyEnqueueEvent(9, 0); // system UI closed
                CompleteOverlapped(overlapped, X_ERROR_SUCCESS, i);
            });
        if (started)
        {
            LOGFN("XamShowKeyboardUI \"{}\" (default \"{}\", {} chars max) -> on-screen keyboard (pending)", WideToAscii(title), WideToAscii(defaultText), bufferLength - 1);
            XamNotifyEnqueueEvent(9, 1); // system UI opened
            return X_ERROR_IO_PENDING;
        }
        LOGFN_WARNING("XamShowKeyboardUI: a text entry is already open");
    }

    // Instant answer: "type" player_name from TorchlightRecomp.toml (UTF-8) if it is set,
    // otherwise accept the game's default text unchanged (like pressing Done straight away).
    // The pet name prompt (English title "Pet Name") uses pet_name instead of player_name.

    std::u16string text;
    if (!configText.empty())
    {
        const std::string& s = configText;
        for (size_t i = 0; i < s.size();)
        {
            uint32_t c = uint8_t(s[i]);
            int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
            c &= extra ? (0x3F >> extra) : 0x7F;
            for (int k = 1; k <= extra && i + k < s.size(); k++) c = (c << 6) | (uint8_t(s[i + k]) & 0x3F);
            i += 1 + extra;
            if (c >= 0x10000) { c -= 0x10000; text += char16_t(0xD800 + (c >> 10)); text += char16_t(0xDC00 + (c & 0x3FF)); }
            else text += char16_t(c);
        }
    }
    else if (defaultText)
    {
        for (uint32_t i = 0; defaultText[i].get() && i < 4096; i++) text += char16_t(defaultText[i].get());
    }

    if (buffer && bufferLength)
    {
        uint32_t i = 0;
        for (; i + 1 < bufferLength && i < text.size(); i++) buffer[i] = uint16_t(text[i]);
        buffer[i] = 0;
    }

    std::string ascii;
    for (char16_t c : text) ascii += c < 0x80 ? char(c) : '?';
    LOGFN("XamShowKeyboardUI \"{}\" (default \"{}\") -> \"{}\" ({})", WideToAscii(title), WideToAscii(defaultText), ascii,
        configText.empty() ? "default text kept" : "from config");

    // Same notifications the system keyboard sends (system UI opened / closed).
    XamNotifyEnqueueEvent(9, 1);
    XamNotifyEnqueueEvent(9, 0);
    return CompleteOverlapped(overlapped, X_ERROR_SUCCESS, uint32_t(text.size()));
}

static uint32_t GenericUI(const char* name)
{
    LOGFN_WARNING("{} - system UI is not available (ignored)", name);
    XamNotifyEnqueueEvent(9, 1);
    XamNotifyEnqueueEvent(9, 0);
    return X_ERROR_SUCCESS;
}

uint32_t XamShowAchievementsUI(uint32_t userIndex, uint32_t unk)
{
    // Step 9b: our local achievement list (ui/achievements.cpp); it sends the system-UI notifications.
    LOGFN("XamShowAchievementsUI(user {}) -> local achievement list", userIndex);
    Achievements::OpenList();
    return X_ERROR_SUCCESS;
}
uint32_t XamShowMarketplaceUI(uint32_t userIndex, uint32_t type, uint64_t offerId, uint32_t contentTypes) { return GenericUI("XamShowMarketplaceUI"); }
uint32_t XamShowMessageComposeUI(uint32_t userIndex) { return GenericUI("XamShowMessageComposeUI"); }
uint32_t XamShowGamerCardUIForXUID(uint32_t userIndex, uint64_t xuid) { return GenericUI("XamShowGamerCardUIForXUID"); }

// ---------------------------------------------------------------------------------------
// Input (UnleashedRecomp, keyboard-to-pad mapping removed until there is a window)

uint32_t XamInputGetCapabilities(uint32_t unk, uint32_t userIndex, uint32_t flags, XAMINPUT_CAPABILITIES* caps)
{
    if (userIndex == 0xFF) // XUSER_INDEX_ANY
        userIndex = 0;
    uint32_t result = hid::GetCapabilities(userIndex, caps);

    if (result == ERROR_SUCCESS)
    {
        ByteSwapInplace(caps->Flags);
        ByteSwapInplace(caps->Gamepad.wButtons);
        ByteSwapInplace(caps->Gamepad.sThumbLX);
        ByteSwapInplace(caps->Gamepad.sThumbLY);
        ByteSwapInplace(caps->Gamepad.sThumbRX);
        ByteSwapInplace(caps->Gamepad.sThumbRY);
        ByteSwapInplace(caps->Vibration.wLeftMotorSpeed);
        ByteSwapInplace(caps->Vibration.wRightMotorSpeed);
    }

    return result;
}

bool AutoBeginPressed(); // kernel/debug_hooks.cpp

uint32_t XamInputGetState(uint32_t userIndex, uint32_t flags, XAMINPUT_STATE* state)
{
    memset(state, 0, sizeof(*state));

    if (userIndex == 0xFF) // XUSER_INDEX_ANY
        userIndex = 0;

    uint32_t result = X_ERROR_DEVICE_NOT_CONNECTED;
    if (userIndex == 0)
    {
        result = hid::GetState(userIndex, state);
        if (!hid::IsInputAllowed() && !InputScript::IsActive())
            state->Gamepad = {};
        if (AutoBeginPressed()) // Step 16: skip the "Begin" box (kernel/debug_hooks.cpp)
        {
            state->Gamepad.wButtons |= XAMINPUT_GAMEPAD_A;
            result = ERROR_SUCCESS;
        }

        static uint16_t lastButtons;
        if (Config::Verbose && state->Gamepad.wButtons != lastButtons)
            LOGFN("[input] pad 0 buttons 0x{:04X}", state->Gamepad.wButtons);
        lastButtons = state->Gamepad.wButtons;
    }

    state->Gamepad.wButtons &= ~hid::g_prohibitedButtons;

    ByteSwapInplace(state->dwPacketNumber);
    ByteSwapInplace(state->Gamepad.wButtons);
    ByteSwapInplace(state->Gamepad.sThumbLX);
    ByteSwapInplace(state->Gamepad.sThumbLY);
    ByteSwapInplace(state->Gamepad.sThumbRX);
    ByteSwapInplace(state->Gamepad.sThumbRY);

    return result;
}

uint32_t XamInputSetState(uint32_t userIndex, uint32_t flags, XAMINPUT_VIBRATION* vibration)
{
    if (!hid::IsInputDeviceController() || !Config::Vibration)
        return X_ERROR_SUCCESS;

    ByteSwapInplace(vibration->wLeftMotorSpeed);
    ByteSwapInplace(vibration->wRightMotorSpeed);

    return hid::SetState(userIndex, vibration);
}

// Keystrokes (XInputGetKeystroke) are generated from pad 0 state changes: the game's menus use
// them. VK_PAD_* codes, KEYDOWN/KEYUP/REPEAT flags like the console.
struct XKEYSTROKE
{
    be<uint16_t> VirtualKey;
    be<uint16_t> Unicode;
    be<uint16_t> Flags;
    uint8_t UserIndex;
    uint8_t HidCode;
};

uint32_t XamInputGetKeystrokeEx(be<uint32_t>* userIndex, uint32_t flags, XKEYSTROKE* keystroke)
{
    struct Key { uint16_t vk; uint16_t flags; };
    static std::mutex s_mutex;
    static std::deque<Key> s_queue;
    static uint32_t s_prevDown; // bit per entry of s_keys below
    static std::array<double, 32> s_repeatAt{};

    std::lock_guard lock(s_mutex);
    const uint32_t wanted = userIndex ? uint32_t(*userIndex) : 0xFF;
    if (wanted != 0 && wanted != 0xFF)
        return X_ERROR_DEVICE_NOT_CONNECTED;

    XAMINPUT_STATE state{};
    hid::GetState(0, &state);
    if (!hid::IsInputAllowed() && !InputScript::IsActive())
        state.Gamepad = {};
    if (AutoBeginPressed()) // Step 16: skip the "Begin" box (menus read keystrokes)
        state.Gamepad.wButtons |= XAMINPUT_GAMEPAD_A;
    const auto& g = state.Gamepad;

    constexpr int16_t STICK = 20000;
    const bool keys[] =
    {
        (g.wButtons & XAMINPUT_GAMEPAD_A) != 0, (g.wButtons & XAMINPUT_GAMEPAD_B) != 0,
        (g.wButtons & XAMINPUT_GAMEPAD_X) != 0, (g.wButtons & XAMINPUT_GAMEPAD_Y) != 0,
        (g.wButtons & XAMINPUT_GAMEPAD_RIGHT_SHOULDER) != 0, (g.wButtons & XAMINPUT_GAMEPAD_LEFT_SHOULDER) != 0,
        g.bLeftTrigger > 30, g.bRightTrigger > 30,
        (g.wButtons & XAMINPUT_GAMEPAD_DPAD_UP) != 0, (g.wButtons & XAMINPUT_GAMEPAD_DPAD_DOWN) != 0,
        (g.wButtons & XAMINPUT_GAMEPAD_DPAD_LEFT) != 0, (g.wButtons & XAMINPUT_GAMEPAD_DPAD_RIGHT) != 0,
        (g.wButtons & XAMINPUT_GAMEPAD_START) != 0, (g.wButtons & XAMINPUT_GAMEPAD_BACK) != 0,
        (g.wButtons & XAMINPUT_GAMEPAD_LEFT_THUMB) != 0, (g.wButtons & XAMINPUT_GAMEPAD_RIGHT_THUMB) != 0,
        g.sThumbLY > STICK, g.sThumbLY < -STICK, g.sThumbLX > STICK, g.sThumbLX < -STICK,
        g.sThumbRY > STICK, g.sThumbRY < -STICK, g.sThumbRX > STICK, g.sThumbRX < -STICK,
    };
    static constexpr uint16_t vks[] =
    {
        0x5800, 0x5801, 0x5802, 0x5803, 0x5804, 0x5805, 0x5806, 0x5807,
        0x5810, 0x5811, 0x5812, 0x5813, 0x5814, 0x5815, 0x5816, 0x5817,
        0x5820, 0x5821, 0x5822, 0x5823, // left stick up/down/right/left
        0x5830, 0x5831, 0x5832, 0x5833, // right stick
    };

    const double now = InputScript::Now();
    for (size_t i = 0; i < std::size(keys); i++)
    {
        const bool was = (s_prevDown >> i) & 1;
        if (keys[i] && !was)
        {
            s_queue.push_back({ vks[i], 0x1 }); // XINPUT_KEYSTROKE_KEYDOWN
            s_repeatAt[i] = now + 0.4;
        }
        else if (!keys[i] && was)
        {
            s_queue.push_back({ vks[i], 0x2 }); // XINPUT_KEYSTROKE_KEYUP
        }
        else if (keys[i] && now >= s_repeatAt[i])
        {
            s_queue.push_back({ vks[i], 0x1 | 0x4 }); // KEYDOWN | REPEAT
            s_repeatAt[i] = now + 0.1;
        }
        s_prevDown = keys[i] ? (s_prevDown | (1u << i)) : (s_prevDown & ~(1u << i));
    }

    // During gameplay the game does not read keystrokes, so held sticks/buttons would pile up
    // repeats that all fire in the next menu. Keep only the newest few.
    while (s_queue.size() > 8)
        s_queue.pop_front();

    if (s_queue.empty())
        return X_ERROR_EMPTY;

    const Key k = s_queue.front();
    s_queue.pop_front();
    if (keystroke)
    {
        keystroke->VirtualKey = k.vk;
        keystroke->Unicode = 0;
        keystroke->Flags = k.flags;
        keystroke->UserIndex = 0;
        keystroke->HidCode = 0;
    }
    if (userIndex)
        *userIndex = 0;
    if (Config::Verbose)
        LOGFN("[input] keystroke 0x{:04X} flags {}", k.vk, k.flags);
    return X_ERROR_SUCCESS;
}

// ---------------------------------------------------------------------------------------
// Messages, loader, memory, misc

uint32_t XMsgInProcessCall(uint32_t app, uint32_t message, be<uint32_t>* param1, be<uint32_t>* param2)
{
    LOG_ONCE("XMsgInProcessCall(app 0x{:X}, msg 0x{:X}) (first call; later ones not logged)", app, message);
    if (message == 0x7001B && param1)
    {
        uint32_t* ptr = (uint32_t*)g_memory.Translate(param1[1]);
        ptr[0] = 0;
        ptr[1] = 0;
    }
    return 0;
}

uint32_t XMsgStartIORequest(uint32_t app, uint32_t message, XXOVERLAPPED* overlapped, void* buffer, uint32_t bufferSize)
{
    // Step 9b: every distinct message is logged once (was: only the first call).
    {
        static std::mutex s_mutex;
        static std::unordered_set<uint64_t> s_seen;
        std::lock_guard lock(s_mutex);
        if (s_seen.insert((uint64_t(app) << 32) | message).second)
            LOGFN("XMsgStartIORequest(app 0x{:X}, msg 0x{:X}, {} bytes) (first time; repeats not logged)", app, message, bufferSize);
    }

    // XUserWriteAchievements -> XGI message 0xB0008 { DWORD count; XUSER_ACHIEVEMENT* list } with
    // XUSER_ACHIEVEMENT { DWORD dwUserIndex; DWORD dwAchievementId; } (big endian).
    if (app == 0xFB && message == 0xB0008 && buffer && bufferSize >= 8)
    {
        const auto* b = reinterpret_cast<const be<uint32_t>*>(buffer);
        const uint32_t count = b[0].get(), list = b[1].get();
        for (uint32_t i = 0; i < count && i < 64 && list; i++)
        {
            const auto* a = reinterpret_cast<const be<uint32_t>*>(g_memory.Translate(list + i * 8));
            Achievements::Unlock(a[1].get(), fmt::format("XUserWriteAchievements, user {}", a[0].get()).c_str());
        }
    }
    return CompleteOverlapped(overlapped, X_ERROR_SUCCESS);
}

uint32_t XMsgCancelIORequest(XXOVERLAPPED* overlapped, uint32_t wait)
{
    return 0;
}

uint32_t XamAlloc(uint32_t flags, uint32_t size, be<uint32_t>* out)
{
    void* p = g_userHeap.Alloc(size);
    if (!p)
        return X_ERROR_FUNCTION_FAILED;
    memset(p, 0, size);
    *out = g_memory.MapVirtual(p);
    return X_ERROR_SUCCESS;
}

uint32_t XamFree(uint32_t address)
{
    if (address)
        g_userHeap.Free(g_memory.Translate(address));
    return X_ERROR_SUCCESS;
}

void XamLoaderLaunchTitle(const char* name, uint32_t flags)
{
    // "Quit Game" (was "Return to Game Library"): the game has already saved; close the window and exit.
    LOGFN("XamLoaderLaunchTitle(\"{}\") - Quit Game; exiting", name ? name : "");
    Video::Shutdown();
    os::logger::Flush();
    std::_Exit(0);
}

void XamLoaderTerminateTitle()
{
    LOGFN("XamLoaderTerminateTitle - the game quit");
    Video::Shutdown();
    os::logger::Flush();
    std::_Exit(0);
}

uint32_t XamGetExecutionId(be<uint32_t>* info)
{
    *info = RtlImageXexHeaderField(g_xex.headerGuest, 0x00040006); // XEX_HEADER_EXECUTION_INFO
    return X_STATUS_SUCCESS;
}

uint32_t XamGetSystemVersion() { return 0x20449700; }
uint32_t XGetAVPack() { return 6; }               // HDMI
uint32_t XGetGameRegion() { return 0x00FF; }      // NTSC-U
uint32_t XGetLanguage() { return Config::Language; }

uint32_t XamSessionCreateHandle(be<uint32_t>* handle)
{
    auto* e = CreateKernelObject<XamEnumerator>();
    *handle = GetKernelHandle(e);
    return X_STATUS_SUCCESS;
}

uint32_t XamSessionRefObjByHandle(uint32_t handle, be<uint32_t>* object)
{
    if (object)
        *object = handle;
    return X_STATUS_SUCCESS;
}

GUEST_IMPORT(XamNotifyCreateListener, XamNotifyCreateListener);
GUEST_IMPORT(XNotifyGetNext, XNotifyGetNext);
GUEST_IMPORT(XamContentCreateEx, XamContentCreateEx);
GUEST_IMPORT(XamContentClose, XamContentClose);
GUEST_IMPORT(XamContentFlush, XamContentFlush);
GUEST_IMPORT(XamContentDelete, XamContentDelete);
GUEST_IMPORT(XamContentGetCreator, XamContentGetCreator);
GUEST_IMPORT(XamContentGetLicenseMask, XamContentGetLicenseMask);
GUEST_IMPORT(XamContentCreateEnumerator, XamContentCreateEnumerator);
GUEST_IMPORT(XamCreateEnumeratorHandle, XamCreateEnumeratorHandle);
GUEST_IMPORT(XamGetPrivateEnumStructureFromHandle, XamGetPrivateEnumStructureFromHandle);
GUEST_IMPORT(XamEnumerate, XamEnumerate);
GUEST_IMPORT(XamUserCreateStatsEnumerator, XamUserCreateStatsEnumerator);
GUEST_IMPORT(XamUserGetSigninState, XamUserGetSigninState);
GUEST_IMPORT(XamUserGetSigninInfo, XamUserGetSigninInfo);
GUEST_IMPORT(XamUserGetXUID, XamUserGetXUID);
GUEST_IMPORT(XamUserGetDeviceContext, XamUserGetDeviceContext);
GUEST_IMPORT(XamWriteGamerTile, XamWriteGamerTile);
GUEST_IMPORT(XamShowMessageBoxUI, XamShowMessageBoxUI);
GUEST_IMPORT(XamShowMessageBoxUIEx, XamShowMessageBoxUIEx);
// Step 8: remembers the guest stack pointer of the call, so the Options button can be told from the
// automatic selection at "Begin" (both pass the same flags; the recompiled code keeps no LR).
PPC_FUNC(__imp__XamShowDeviceSelectorUI)
{
    static std::atomic<bool> s_logged;
    if (!s_logged.exchange(true, std::memory_order_relaxed)) ImportTrace("XamShowDeviceSelectorUI");
    g_deviceSelectorCaller = ctx.r1.u32;
    HostToGuestFunction<XamShowDeviceSelectorUI>(ctx, base);
}
GUEST_IMPORT(XamShowSigninUI, XamShowSigninUI);
GUEST_IMPORT(XamShowKeyboardUI, XamShowKeyboardUI);
GUEST_IMPORT(XamShowAchievementsUI, XamShowAchievementsUI);
GUEST_IMPORT(XamShowMarketplaceUI, XamShowMarketplaceUI);
GUEST_IMPORT(XamShowMessageComposeUI, XamShowMessageComposeUI);
GUEST_IMPORT(XamShowGamerCardUIForXUID, XamShowGamerCardUIForXUID);
GUEST_IMPORT(XamInputGetCapabilities, XamInputGetCapabilities);
GUEST_IMPORT(XamInputGetState, XamInputGetState);
GUEST_IMPORT(XamInputSetState, XamInputSetState);
GUEST_IMPORT(XamInputGetKeystrokeEx, XamInputGetKeystrokeEx);
GUEST_IMPORT(XMsgInProcessCall, XMsgInProcessCall);
GUEST_IMPORT(XMsgStartIORequest, XMsgStartIORequest);
GUEST_IMPORT(XMsgCancelIORequest, XMsgCancelIORequest);
GUEST_IMPORT(XamAlloc, XamAlloc);
GUEST_IMPORT(XamFree, XamFree);
GUEST_IMPORT(XamLoaderLaunchTitle, XamLoaderLaunchTitle);
GUEST_IMPORT(XamLoaderTerminateTitle, XamLoaderTerminateTitle);
GUEST_IMPORT(XamGetExecutionId, XamGetExecutionId);
GUEST_IMPORT(XamGetSystemVersion, XamGetSystemVersion);
GUEST_IMPORT(XGetAVPack, XGetAVPack);
GUEST_IMPORT(XGetGameRegion, XGetGameRegion);
GUEST_IMPORT(XGetLanguage, XGetLanguage);
GUEST_IMPORT(XamSessionCreateHandle, XamSessionCreateHandle);
GUEST_IMPORT(XamSessionRefObjByHandle, XamSessionRefObjByHandle);

// ---------------------------------------------------------------------------------------
// Networking (xam NetDll_*): no network. Everything fails cleanly, logged once.
// The first argument of every NetDll call is the caller type.

constexpr uint32_t SOCKET_ERROR_VALUE = 0xFFFFFFFF;
constexpr uint32_t X_WSAENETDOWN = 10050;

GUEST_IMPORT_STUB(NetDll_WSAStartup, 0);
GUEST_IMPORT_STUB(NetDll_WSACleanup, 0);
GUEST_IMPORT_STUB(NetDll_WSAGetLastError, X_WSAENETDOWN);
GUEST_IMPORT_STUB(NetDll_socket, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_closesocket, 0);
GUEST_IMPORT_STUB(NetDll_ioctlsocket, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_setsockopt, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_bind, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_connect, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_listen, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_accept, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_select, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_recv, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_send, SOCKET_ERROR_VALUE);
GUEST_IMPORT_STUB(NetDll_inet_addr, 0xFFFFFFFF);
GUEST_IMPORT_STUB(NetDll___WSAFDIsSet, 0);
GUEST_IMPORT_STUB(NetDll_XNetStartup, 0);
GUEST_IMPORT_STUB(NetDll_XNetCleanup, 0);
GUEST_IMPORT_STUB(NetDll_XNetServerToInAddr, X_WSAENETDOWN);
GUEST_IMPORT_STUB(NetDll_XNetUnregisterInAddr, 0);
GUEST_IMPORT_STUB(NetDll_XNetConnect, X_WSAENETDOWN);
GUEST_IMPORT_STUB(NetDll_XNetGetConnectStatus, 3); // XNET_CONNECT_STATUS_LOST
GUEST_IMPORT_STUB(NetDll_XNetDnsLookup, X_WSAENETDOWN);
GUEST_IMPORT_STUB(NetDll_XNetDnsRelease, 0);

// int XNetInAddrToString(caller, IN_ADDR ina, char* buffer, int length)
PPC_FUNC(__imp__NetDll_XNetInAddrToString)
{
    static std::atomic<bool> s_logged;
    if (!s_logged.exchange(true)) ImportStub("NetDll_XNetInAddrToString", 0);
    uint32_t addr = ctx.r4.u32;
    char* buffer = ctx.r5.u32 ? (char*)g_memory.Translate(ctx.r5.u32) : nullptr;
    if (buffer && ctx.r6.u32)
        snprintf(buffer, ctx.r6.u32, "%u.%u.%u.%u", addr >> 24, (addr >> 16) & 0xFF, (addr >> 8) & 0xFF, addr & 0xFF);
    ctx.r3.u64 = 0;
}
