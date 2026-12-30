#include <stdafx.h>
#include "input_script.h"
#include <sstream>
#include <gpu/video.h>
#include <os/logger.h>
#include <ui/settings_menu.h>
#include <ui/achievements.h>
#include <hid/kbm_input.h>
#include <hid/mouse_pick.h>
#include <kernel/memory.h>

namespace DevConsole { void Queue(const std::string& text); }

// Scripted pad input for automated tests, plus a keyboard mapping so the game can be
// played without a controller. Both are merged into pad 0 by hid::GetState.

namespace
{
    enum class EventType { Button, Stick, Trigger, Shot, Quit, Debug, Mouse, Key, MouseButton, Text, Achieve };

    struct Event
    {
        double time = 0;
        double duration = 0;
        EventType type = EventType::Button;
        uint16_t buttons = 0;
        int side = 0; // 0 = left, 1 = right
        float x = 0, y = 0;
        std::filesystem::path file;
        bool fired = false;
        bool released = false; // Step 9b: key / mouse button up sent
        int code = 0;          // Step 9b: key / mouse code
        std::string text;      // Step 9b: "type" text
        uint64_t hash = 0;
    };

    constexpr int kReal = 99; // Event::side marker for "real ..." lines
    std::vector<Event> g_events;
    std::mutex g_mutex;

    // Step 11: "pressif <chain> <float> <button> [timeout]" - press the button once the float at the
    // address chain is above the value (checked every frame).
    struct Watcher { std::string chain; float threshold = 0; uint16_t button = 0; double until = 0; bool done = false; bool armed = false; };
    std::vector<Watcher> g_watchers;

    // address chain: hex base, then ">off" (load the word at addr+off) or "+off" (add), decimal offsets; 0 = bad
    uint32_t ResolveChain(const std::string& t)
    {
        auto load = [](uint32_t a) { return ByteSwap(*reinterpret_cast<const uint32_t*>(g_memory.Translate(a))); };
        size_t i = 0;
        while (i < t.size() && isxdigit((unsigned char)t[i])) i++;
        uint32_t addr = uint32_t(strtoul(t.substr(0, i).c_str(), nullptr, 16));
        while (i < t.size())
        {
            const char op = t[i++];
            size_t j = i;
            while (j < t.size() && isdigit((unsigned char)t[j])) j++;
            const uint32_t off = uint32_t(strtoul(t.substr(i, j - i).c_str(), nullptr, 10));
            i = j;
            if (op == '>') { const uint32_t a = addr + off; addr = (a >= 0x40000000 && a < 0xC0000000) ? load(a) : 0; if (!addr) return 0; }
            else if (op == '+') addr += off;
            else return 0;
        }
        return (addr >= 0x40000000 && addr < 0xC0000000) ? addr : 0;
    }
    bool g_active = false;
    const auto g_start = std::chrono::steady_clock::now();

    uint16_t ParseButton(std::string name)
    {
        for (auto& c : name) c = char(toupper((unsigned char)c));
        static const std::pair<const char*, uint16_t> names[] =
        {
            { "A", XAMINPUT_GAMEPAD_A }, { "B", XAMINPUT_GAMEPAD_B }, { "X", XAMINPUT_GAMEPAD_X }, { "Y", XAMINPUT_GAMEPAD_Y },
            { "START", XAMINPUT_GAMEPAD_START }, { "BACK", XAMINPUT_GAMEPAD_BACK },
            { "UP", XAMINPUT_GAMEPAD_DPAD_UP }, { "DOWN", XAMINPUT_GAMEPAD_DPAD_DOWN },
            { "LEFT", XAMINPUT_GAMEPAD_DPAD_LEFT }, { "RIGHT", XAMINPUT_GAMEPAD_DPAD_RIGHT },
            { "LB", XAMINPUT_GAMEPAD_LEFT_SHOULDER }, { "RB", XAMINPUT_GAMEPAD_RIGHT_SHOULDER },
            { "LS", XAMINPUT_GAMEPAD_LEFT_THUMB }, { "RS", XAMINPUT_GAMEPAD_RIGHT_THUMB },
            { "GUIDE", 0x0400 }, { "PS", 0x0400 }, // Step 8: opens / closes the PC settings menu
        };
        for (auto& [n, b] : names)
            if (name == n)
                return b;
        return 0;
    }

    int16_t ToAxis(float v)
    {
        v = std::clamp(v, -1.0f, 1.0f);
        return int16_t(v * 32767.0f);
    }
}

double InputScript::Now()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
}

bool InputScript::IsActive()
{
    return g_active;
}

// Parses one script line. Time: "at 12" (absolute, seconds since program start), "at +2" (relative to the
// previous line's time; for the live pipe: relative to now) or no "at" at all (pipe only: now).
static bool ParseLine(std::string line, int lineNumber, double& lastTime, bool live, const std::filesystem::path& dir, Event& e)
{
    if (auto hash = line.find('#'); hash != std::string::npos)
        line.resize(hash);

    std::istringstream ss(line);
    std::string first, cmd;
    if (!(ss >> first))
        return false;

    if (first == "at")
    {
        std::string t;
        if (!(ss >> t >> cmd))
        {
            LOGFN_WARNING("Input script line {}: expected 'at <seconds> <command>'", lineNumber);
            return false;
        }
        if (!t.empty() && t[0] == '+')
            e.time = (live ? InputScript::Now() : lastTime) + atof(t.c_str() + 1);
        else
            e.time = atof(t.c_str());
    }
    else if (live)
    {
        cmd = first;
        e.time = InputScript::Now();
    }
    else
    {
        LOGFN_WARNING("Input script line {}: expected 'at <seconds> <command>'", lineNumber);
        return false;
    }
    lastTime = e.time;
    for (auto& c : cmd) c = char(tolower((unsigned char)c));
    // Step 12c: "real <mouse|click|key|type|wheel ...>" = the same input as real SDL keyboard / mouse
    // events (KbmInput::PushReal*), i.e. through the path a real mouse and keyboard take.
    if (cmd == "real")
    {
        if (!(ss >> cmd)) return false;
        for (auto& c : cmd) c = char(tolower((unsigned char)c));
        e.side = kReal;
    }

    bool ok = true;
    if (cmd == "press" || cmd == "hold")
    {
        std::string button;
        ss >> button;
        e.type = EventType::Button;
        e.buttons = ParseButton(button);
        e.duration = 0.15;
        if (cmd == "hold" && !(ss >> e.duration))
            ok = false;
        ok = ok && e.buttons != 0;
    }
    else if (cmd == "stick" || cmd == "trigger")
    {
        std::string side;
        ss >> side;
        e.side = (side == "R" || side == "r") ? 1 : 0;
        if (cmd == "stick")
        {
            e.type = EventType::Stick;
            ok = bool(ss >> e.x >> e.y >> e.duration);
        }
        else
        {
            e.type = EventType::Trigger;
            ok = bool(ss >> e.x >> e.duration);
        }
    }
    else if (cmd == "shot")
    {
        std::string file;
        ss >> file;
        e.type = EventType::Shot;
        e.file = file;
        if (e.file.is_relative())
            e.file = dir / e.file;
        ok = !file.empty();
    }
    else if (cmd == "mouse" || cmd == "wheel")
    {
        // Step 8 (settings menu tests): "mouse X Y" moves, "wheel X Y N" scrolls, X/Y in 1280x720 units.
        e.type = EventType::Mouse;
        e.buttons = 0;
        ok = bool(ss >> e.x >> e.y);
        if (cmd == "wheel")
        {
            e.buttons = 2;
            ok = ok && bool(ss >> e.duration);
        }
    }
    else if (cmd == "click")
    {
        // Step 9b: "click X Y [L|R|M] [seconds]" = move there and press a mouse button (default left, 0.08 s).
        e.type = EventType::MouseButton;
        ok = bool(ss >> e.x >> e.y);
        std::string which;
        e.code = KbmInput::MOUSE_LEFT;
        e.duration = 0.08;
        if (ss >> which)
        {
            if (which == "R" || which == "r") e.code = KbmInput::MOUSE_RIGHT;
            else if (which == "M" || which == "m") e.code = KbmInput::MOUSE_MIDDLE;
            else if (which != "L" && which != "l") e.duration = atof(which.c_str());
            double d;
            if (ss >> d) e.duration = d;
        }
    }
    else if (cmd == "key")
    {
        // Step 9b: "key NAME [seconds]" = press a keyboard key (SDL names: F, 1, Escape, Return, Left_Shift, ...).
        std::string name;
        ss >> name;
        e.type = EventType::Key;
        e.code = KbmInput::ParseKeyName(name);
        e.duration = 0.12;
        double d;
        if (ss >> d) e.duration = d;
        ok = e.code > 0;
    }
    else if (cmd == "type")
    {
        // Step 9b: "type Some Text" = text typed on the keyboard (for the name entry)
        e.type = EventType::Text;
        std::getline(ss, e.text);
        if (!e.text.empty() && e.text[0] == ' ') e.text.erase(0, 1);
        ok = !e.text.empty();
    }
    else if (cmd == "achieve")
    {
        // Step 9b debug: unlock an achievement directly (tests the toast / list)
        e.type = EventType::Achieve;
        ok = bool(ss >> e.code);
    }
    else if (cmd == "console")
    {
        // Step 10 (playthrough tests): "console LEVELUP" runs a command of the game's own developer console
        // (kernel/debug_hooks.cpp DevConsole; the XBLA build keeps the console code but has no way to open it).
        e.type = EventType::Debug;
        e.buttons = 5;
        std::getline(ss, e.text);
        if (!e.text.empty() && e.text[0] == ' ') e.text.erase(0, 1);
        ok = !e.text.empty();
    }
    else if (cmd == "peek" || cmd == "poke")
    {
        // Step 10 debug: "peek <hex addr> [count]" logs guest words, "poke <hex addr> <hex value>" writes one
        // (addresses may be written as base+offset chains: "42D66858>56+296" = *(0x42D66858+56)+296).
        e.type = EventType::Debug;
        e.buttons = cmd == "peek" ? 6 : 7;
        ss >> e.text;
        std::string v;
        if (ss >> v) e.hash = strtoull(v.c_str(), nullptr, 16); else e.hash = 1;
        ok = !e.text.empty() && (cmd == "peek" || !v.empty());
    }
    else if (cmd == "units")
    {
        // Step 11 test helper: log every live unit (hid/mouse_pick.cpp)
        e.type = EventType::Debug;
        e.buttons = 8;
    }
    else if (cmd == "pressif")
    {
        Watcher w;
        std::string button;
        double timeout = 30;
        ok = bool(ss >> w.chain >> w.threshold >> button);
        ss >> timeout;
        w.button = ParseButton(button);
        w.until = InputScript::Now() + timeout;
        ok = ok && w.button != 0;
        if (ok)
        {
            g_watchers.push_back(w); // (parsed on the main loop thread under g_mutex's caller, see PollPipe)
            e.type = EventType::Debug;
            e.buttons = 10; // no-op event, just for the log
        }
    }
    else if (cmd == "goto")
    {
        // Step 11 test helper: walk to a unit (name substring or hex address) and press Cross
        e.type = EventType::Debug;
        e.buttons = 9;
        std::getline(ss, e.text);
        if (!e.text.empty() && e.text[0] == ' ') e.text.erase(0, 1);
        ok = !e.text.empty();
    }
    else if (cmd == "quit")
    {
        e.type = EventType::Quit;
    }
    else if (cmd == "memdump")
    {
        // Step 9b debug: "memdump file" writes guest memory (0x40000000-0x50000000, the XEX image,
        // 0xA0000000-0xA8000000) to a file, for finding game state by comparing snapshots.
        std::string file;
        ss >> file;
        e.type = EventType::Debug;
        e.buttons = 4;
        e.file = file;
        if (e.file.is_relative())
            e.file = dir / e.file;
        ok = !file.empty();
    }
    else if (cmd == "drawlog" || cmd == "skip" || cmd == "unskip" || cmd == "unskipall")
    {
        // Debug: drawlog = log every draw of the next frame; skip/unskip <shader hash hex>.
        e.type = EventType::Debug;
        e.buttons = cmd == "drawlog" ? 0 : cmd == "skip" ? 1 : cmd == "unskip" ? 2 : 3;
        if (e.buttons == 1 || e.buttons == 2)
        {
            std::string h;
            ss >> h;
            e.hash = strtoull(h.c_str(), nullptr, 16);
            ok = !h.empty();
        }
    }
    else
    {
        ok = false;
    }

    if (!ok)
        LOGFN_WARNING("Input script line {} not understood: {}", lineNumber, line);
    return ok;
}

bool InputScript::Load(const std::filesystem::path& path)
{
    std::ifstream in(path);
    if (!in)
    {
        LOGFN_ERROR("Input script not found: {}", (const char*)path.u8string().c_str());
        return false;
    }

    std::vector<Event> events;
    std::string line;
    int lineNumber = 0;
    double lastTime = 0;
    while (std::getline(in, line))
    {
        lineNumber++;
        if (lineNumber == 1 && line.size() >= 3 && (uint8_t)line[0] == 0xEF && (uint8_t)line[1] == 0xBB && (uint8_t)line[2] == 0xBF)
            line.erase(0, 3); // UTF-8 BOM (PowerShell's Set-Content -Encoding utf8)
        Event e;
        if (ParseLine(line, lineNumber, lastTime, false, path.parent_path(), e))
            events.push_back(e);
    }

    std::lock_guard lock(g_mutex);
    g_events.insert(g_events.end(), events.begin(), events.end());
    g_active = true;
    LOGFN("Input script {}: {} events", (const char*)path.u8string().c_str(), events.size());
    return true;
}

// Live command file (--input-pipe <file>): lines appended to the file while the game runs are executed
// right away (or "at +N"). Lets a test driver (or a person) play step by step without restarting.
namespace
{
    std::filesystem::path g_pipePath;
    std::streamoff g_pipeOffset = 0;
    int g_pipeLine = 0;
    std::string g_pipePartial;
}

bool InputScript::OpenPipe(const std::filesystem::path& path)
{
    std::error_code ec;
    g_pipePath = path;
    g_pipeOffset = std::filesystem::exists(path, ec) ? std::streamoff(std::filesystem::file_size(path, ec)) : 0; // ignore old content
    std::lock_guard lock(g_mutex);
    g_active = true;
    LOGFN("Input pipe {} (starting at byte {})", (const char*)path.u8string().c_str(), (long long)g_pipeOffset);
    return true;
}

static void PollPipe()
{
    if (g_pipePath.empty())
        return;
    std::ifstream in(g_pipePath, std::ios::binary);
    if (!in)
        return;
    in.seekg(0, std::ios::end);
    std::streamoff size = in.tellg();
    if (size < g_pipeOffset)
        g_pipeOffset = 0; // file was replaced
    if (size == g_pipeOffset)
        return;
    in.seekg(g_pipeOffset);
    std::string data(size_t(size - g_pipeOffset), ' ');
    in.read(data.data(), data.size());
    g_pipeOffset = size;
    g_pipePartial += data;

    size_t pos;
    while ((pos = g_pipePartial.find('\n')) != std::string::npos)
    {
        std::string line = g_pipePartial.substr(0, pos);
        g_pipePartial.erase(0, pos + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        double lastTime = InputScript::Now();
        Event e;
        if (ParseLine(line, ++g_pipeLine, lastTime, true, g_pipePath.parent_path(), e))
        {
            LOGFN("[pipe] {}", line);
            std::lock_guard lock(g_mutex);
            g_events.push_back(e);
        }
    }
}

void InputScript::Apply(XAMINPUT_GAMEPAD& pad)
{
    // Step 9b: the old fixed keyboard-to-pad table (Step 6f) is replaced by the PC controls in
    // hid/kbm_input.cpp (mouse + Torchlight PC keys, rebindable).
    KbmInput::Apply(pad);

    if (!g_active)
        return;

    const double now = Now();
    std::lock_guard lock(g_mutex);
    for (auto& e : g_events)
    {
        if (now < e.time || now >= e.time + e.duration)
            continue;

        switch (e.type)
        {
        case EventType::Button:
            pad.wButtons |= e.buttons;
            break;
        case EventType::Stick:
            if (e.side == 0) { pad.sThumbLX = ToAxis(e.x); pad.sThumbLY = ToAxis(e.y); }
            else { pad.sThumbRX = ToAxis(e.x); pad.sThumbRY = ToAxis(e.y); }
            break;
        case EventType::Trigger:
            (e.side == 0 ? pad.bLeftTrigger : pad.bRightTrigger) = uint8_t(std::clamp(e.x, 0.0f, 1.0f) * 255.0f);
            break;
        default:
            break;
        }
    }
}

bool InputScript::Update()
{
    if (!g_active)
        return true;

    static double lastPoll = 0;
    if (Now() - lastPoll > 0.05)
    {
        lastPoll = Now();
        PollPipe();
    }

    const double now = Now();
    std::lock_guard lock(g_mutex);
    // Step 11: "pressif" watchers (fishing: press Cross the moment the bite timer is positive)
    for (auto& w : g_watchers)
    {
        if (w.done) continue;
        if (now > w.until) { w.done = true; LOGFN("[script] pressif {}: timed out", w.chain); continue; }
        const uint32_t addr = ResolveChain(w.chain);
        if (addr == 0) continue;
        const uint32_t bits = ByteSwap(*reinterpret_cast<const uint32_t*>(g_memory.Translate(addr)));
        float f;
        memcpy(&f, &bits, 4);
        if (!(f > w.threshold))
            w.armed = true; // only a rise above the value counts (not a stale value from before)
        else if (w.armed)
        {
            Event e;
            e.time = now;
            e.duration = 0.15;
            e.type = EventType::Button;
            e.buttons = w.button;
            g_events.push_back(e);
            w.done = true;
            LOGFN("[script] pressif {}: value {:.3f} > {:.3f}, pressed", w.chain, f, w.threshold);
        }
    }
    for (auto& e : g_events)
    {
        // Step 9b: key / mouse button releases
        if (e.fired && !e.released && (e.type == EventType::Key || e.type == EventType::MouseButton) && now >= e.time + e.duration)
        {
            e.released = true;
            if (e.side == kReal && e.type == EventType::Key) KbmInput::PushRealKey(e.code, false);
            else if (e.side == kReal) KbmInput::PushRealMouseButton(e.code, false, e.x, e.y);
            else if (e.type == EventType::Key) KbmInput::ScriptKey(e.code, false);
            else if (!SettingsMenu::IsOpen()) KbmInput::ScriptMouseButton(e.code, false);
        }

        if (e.fired || now < e.time)
            continue;

        if (e.type == EventType::Button || e.type == EventType::Stick || e.type == EventType::Trigger)
        {
            e.fired = true;
            KbmInput::NoteControllerUsed();
            LOGFN("[script] {:.1f}s input event (buttons 0x{:04X}, stick {:.2f},{:.2f})", now, e.buttons, e.x, e.y);
        }
        else if (e.type == EventType::Key && e.side == kReal)
        {
            e.fired = true;
            KbmInput::PushRealKey(e.code, true);
            LOGFN("[script] {:.1f}s real key {} ({:.2f} s)", now, KbmInput::CodeName(e.code), e.duration);
        }
        else if (e.type == EventType::MouseButton && e.side == kReal)
        {
            e.fired = true;
            KbmInput::PushRealMouseMove(e.x, e.y);
            KbmInput::PushRealMouseButton(e.code, true, e.x, e.y);
            LOGFN("[script] {:.1f}s real click {} at {:.0f},{:.0f} ({:.2f} s)", now, KbmInput::CodeName(e.code), e.x, e.y, e.duration);
        }
        else if (e.type == EventType::Text && e.side == kReal)
        {
            e.fired = true;
            for (char c : e.text) KbmInput::PushRealText(std::string(1, c));
            LOGFN("[script] {:.1f}s real type \"{}\"", now, e.text);
        }
        else if (e.type == EventType::Mouse && e.side == kReal)
        {
            e.fired = true;
            if (e.buttons == 2) KbmInput::PushRealWheel(float(e.duration));
            else KbmInput::PushRealMouseMove(e.x, e.y);
            e.duration = 0;
            LOGFN("[script] {:.1f}s real mouse {:.0f},{:.0f}{}", now, e.x, e.y, e.buttons == 2 ? " wheel" : "");
        }
        else if (e.type == EventType::Key)
        {
            e.fired = true;
            KbmInput::ScriptKey(e.code, true);
            LOGFN("[script] {:.1f}s key {} ({:.2f} s)", now, KbmInput::CodeName(e.code), e.duration);
        }
        else if (e.type == EventType::MouseButton)
        {
            e.fired = true;
            KbmInput::ScriptMouseMove(e.x, e.y);
            if (SettingsMenu::IsOpen())
            {
                if (e.code == KbmInput::MOUSE_LEFT)
                    SettingsMenu::ScriptMouse(e.x, e.y, true, 0.0f);
                e.released = true;
            }
            else
            {
                KbmInput::ScriptMouseButton(e.code, true);
            }
            LOGFN("[script] {:.1f}s click {} at {:.0f},{:.0f} ({:.2f} s)", now, KbmInput::CodeName(e.code), e.x, e.y, e.duration);
        }
        else if (e.type == EventType::Text)
        {
            e.fired = true;
            KbmInput::ScriptText(e.text);
            LOGFN("[script] {:.1f}s type \"{}\"", now, e.text);
        }
        else if (e.type == EventType::Achieve)
        {
            e.fired = true;
            Achievements::Unlock(uint32_t(e.code), "script");
        }
        else if (e.type == EventType::Shot)
        {
            e.fired = true;
            LOGFN("[script] {:.1f}s screenshot {} ({} frames so far)", now, (const char*)e.file.u8string().c_str(), Video::GetPresentedFrameCount());
            Video::RequestScreenshot(e.file);
        }
        else if (e.type == EventType::Mouse)
        {
            e.fired = true;
            if (SettingsMenu::IsOpen())
                SettingsMenu::ScriptMouse(e.x, e.y, e.buttons == 1, e.buttons == 2 ? float(e.duration) : 0.0f);
            else if (e.buttons == 2)
                KbmInput::ScriptWheel(float(e.duration));
            KbmInput::ScriptMouseMove(e.x, e.y);
            e.duration = 0;
            LOGFN("[script] {:.1f}s mouse {:.0f},{:.0f}{}", now, e.x, e.y, e.buttons == 1 ? " click" : e.buttons == 2 ? " wheel" : "");
        }
        else if (e.type == EventType::Quit)
        {
            e.fired = true;
            LOGFN("[script] {:.1f}s quit", now);
            return false;
        }
        else if (e.type == EventType::Debug)
        {
            e.fired = true;
            if (e.buttons == 6 || e.buttons == 7)
            {
                // address chain: hex base, then ">off" (load the word at addr+off) or "+off" (add), decimal offsets
                auto load = [](uint32_t a) { return ByteSwap(*reinterpret_cast<const uint32_t*>(g_memory.Translate(a))); };
                const std::string& t = e.text;
                size_t i = 0;
                while (i < t.size() && isxdigit((unsigned char)t[i])) i++;
                uint32_t addr = uint32_t(strtoul(t.substr(0, i).c_str(), nullptr, 16));
                bool bad = false;
                while (i < t.size() && !bad)
                {
                    const char op = t[i++];
                    size_t j = i;
                    while (j < t.size() && isdigit((unsigned char)t[j])) j++;
                    const uint32_t off = uint32_t(strtoul(t.substr(i, j - i).c_str(), nullptr, 10));
                    i = j;
                    if (op == '>') { const uint32_t a = addr + off; addr = (a >= 0x40000000 && a < 0xC0000000) ? load(a) : 0; bad = addr == 0; }
                    else if (op == '+') addr += off;
                    else bad = true;
                }
                if (bad || addr < 0x40000000 || addr >= 0xC0000000)
                {
                    LOGFN("[script] {} {}: bad address", e.buttons == 6 ? "peek" : "poke", t);
                    continue;
                }
                if (e.buttons == 7)
                {
                    *reinterpret_cast<uint32_t*>(g_memory.Translate(addr)) = ByteSwap(uint32_t(e.hash));
                    LOGFN("[script] poke 0x{:08X} = 0x{:08X}", addr, uint32_t(e.hash));
                }
                else
                {
                    std::string line;
                    for (uint32_t k = 0; k < std::min<uint64_t>(e.hash, 64); k++)
                        line += fmt::format(" {:08X}", load(addr + k * 4));
                    LOGFN("[script] peek 0x{:08X}:{}", addr, line);
                }
                continue;
            }
            if (e.buttons == 8)
            {
                MousePick::RequestUnitDump();
                continue;
            }
            if (e.buttons == 10)
                continue; // pressif (handled by the watcher list)
            if (e.buttons == 9)
            {
                MousePick::RequestGoto(e.text);
                continue;
            }
            if (e.buttons == 5)
            {
                DevConsole::Queue(e.text);
                LOGFN("[script] {:.1f}s console \"{}\"", now, e.text);
                continue;
            }
            if (e.buttons == 4)
            {
                std::ofstream out(e.file, std::ios::binary);
                const std::pair<uint32_t, uint32_t> ranges[] = { { 0x40000000, 0x50000000 }, { 0x82000000, 0x835C0000 }, { 0xA0000000, 0xA8000000 } };
                for (auto [b, en] : ranges)
                    out.write((const char*)g_memory.Translate(b), std::streamsize(en - b));
                LOGFN("[script] {:.1f}s memory dump {}", now, (const char*)e.file.u8string().c_str());
                continue;
            }
            if (e.buttons == 0) Video::RequestDrawLog();
            else if (e.buttons == 1) Video::SetSkipShader(e.hash, true);
            else if (e.buttons == 2) Video::SetSkipShader(e.hash, false);
            else Video::ClearSkipShaders();
            LOGFN("[script] {:.1f}s debug command {} {:016X}", now, e.buttons, e.hash);
        }
    }
    return true;
}
