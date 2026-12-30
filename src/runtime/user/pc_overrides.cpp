// Step 7 - PC polish: PC / PlayStation wording and Xbox LIVE menu removal. See pc_overrides.h.
#include <stdafx.h>
#include "pc_overrides.h"
#include "config.h"
#include <os/logger.h>
#include <kernel/io/file_system.h>
#include <regex>

#define STBI_NO_STDIO
#define STBI_ONLY_PNG
#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h> // only its zlib inflate (stbi_zlib_decode_noheader_buffer) is used

// =============================================================================================
// Zip (pak.zip): central directory + stored/deflate entries
// =============================================================================================

static uint16_t Le16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
static uint32_t Le32(const uint8_t* p) { return uint32_t(p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24)); }

struct ZipIndex
{
    struct Entry { uint32_t method, compSize, size, localOffset; size_t cdPos, cdLen; };
    std::filesystem::path path;
    std::unordered_map<std::string, Entry> entries; // lower-case name -> entry
    std::vector<uint8_t> cd;                        // raw central directory
    uint32_t cdOffset = 0;
    uint16_t entryCount = 0;
};

static std::string Lower(std::string_view s)
{
    std::string r(s);
    for (auto& c : r) c = char(tolower(uint8_t(c)));
    return r;
}

// Step 26: pak.zip may be inside the game pak (Torchlight.pak), so it is read through FileSystem::Reader.
static bool LoadZipIndex(const std::filesystem::path& path, ZipIndex& index)
{
    FileSystem::Reader f;
    if (!f.Open(path))
        return false;
    const uint64_t size = f.Size();
    const uint64_t tail = std::min<uint64_t>(size, 65557);
    std::vector<uint8_t> buf(tail);
    if (f.Read(size - tail, buf.data(), tail) != tail)
        return false;
    int64_t eocd = -1;
    for (int64_t i = int64_t(tail) - 22; i >= 0; i--)
        if (Le32(&buf[i]) == 0x06054B50) { eocd = i; break; }
    if (eocd < 0)
        return false;
    const uint32_t cdSize = Le32(&buf[eocd + 12]), cdOffset = Le32(&buf[eocd + 16]);
    std::vector<uint8_t> cd(cdSize);
    if (f.Read(cdOffset, cd.data(), cdSize) != cdSize)
        return false;
    for (size_t p = 0; p + 46 <= cd.size() && Le32(&cd[p]) == 0x02014B50;)
    {
        const uint16_t nameLen = Le16(&cd[p + 28]), extraLen = Le16(&cd[p + 30]), commentLen = Le16(&cd[p + 32]);
        const size_t len = 46 + nameLen + extraLen + commentLen;
        ZipIndex::Entry e{ Le16(&cd[p + 10]), Le32(&cd[p + 20]), Le32(&cd[p + 24]), Le32(&cd[p + 42]), p, len };
        index.entries[Lower(std::string_view(reinterpret_cast<const char*>(&cd[p + 46]), nameLen))] = e;
        index.entryCount++;
        p += len;
    }
    index.cd = std::move(cd);
    index.cdOffset = cdOffset;
    index.path = path;
    return true;
}

static bool ReadZip(const ZipIndex& index, std::string_view name, std::vector<uint8_t>& out)
{
    auto it = index.entries.find(Lower(name));
    if (it == index.entries.end())
        return false;
    const auto& e = it->second;
    FileSystem::Reader f;
    uint8_t local[30];
    if (!f.Open(index.path) || f.Read(e.localOffset, local, 30) != 30 || Le32(local) != 0x04034B50)
        return false;
    std::vector<uint8_t> comp(e.compSize);
    if (f.Read(uint64_t(e.localOffset) + 30 + Le16(local + 26) + Le16(local + 28), comp.data(), e.compSize) != e.compSize)
        return false;
    if (e.method == 0)
    {
        out = std::move(comp);
        return true;
    }
    if (e.method != 8)
        return false;
    out.resize(e.size);
    const int n = stbi_zlib_decode_noheader_buffer(reinterpret_cast<char*>(out.data()), int(out.size()),
        reinterpret_cast<const char*>(comp.data()), int(comp.size()));
    return n == int(e.size);
}

static std::mutex g_zipMutex;
static ZipIndex g_zipIndex;

static const ZipIndex* GetZipIndex(const std::filesystem::path& zip)
{
    if (g_zipIndex.path != zip)
    {
        g_zipIndex = ZipIndex();
        if (!LoadZipIndex(zip, g_zipIndex))
            return nullptr;
    }
    return &g_zipIndex;
}

bool PcOverrides::ReadZipEntry(const std::filesystem::path& zip, std::string_view name, std::vector<uint8_t>& out)
{
    std::lock_guard lock(g_zipMutex);
    auto index = GetZipIndex(zip);
    return index && ReadZip(*index, name, out);
}

std::vector<std::string> PcOverrides::ListZipEntries(const std::filesystem::path& zip, std::string_view prefix)
{
    // Step 36: lower-case names of the entries that start with prefix (lower case)
    std::lock_guard lock(g_zipMutex);
    std::vector<std::string> names;
    if (auto index = GetZipIndex(zip))
        for (const auto& [name, e] : index->entries)
            if (name.starts_with(prefix))
                names.push_back(name);
    std::sort(names.begin(), names.end());
    return names;
}

static uint32_t Crc32(const uint8_t* data, size_t size)
{
    static uint32_t table[256];
    static bool init = false;
    if (!init)
    {
        for (uint32_t i = 0; i < 256; i++)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; i++)
        crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

// Makes the game see pak.zip with some entries replaced: the real file up to its central directory,
// then (in memory) the new entries stored uncompressed, a central directory pointing at them, and a
// new end record. The real pak.zip is never written.
static bool OverlayZipEntries(const std::filesystem::path& zip, const std::map<std::string, std::vector<uint8_t>>& replaced)
{
    std::lock_guard lock(g_zipMutex);
    auto index = GetZipIndex(zip);
    if (index == nullptr)
        return false;

    std::vector<uint8_t> tail;
    auto put16 = [&](std::vector<uint8_t>& v, uint32_t x) { v.push_back(uint8_t(x)); v.push_back(uint8_t(x >> 8)); };
    auto put32 = [&](std::vector<uint8_t>& v, uint32_t x) { for (int i = 0; i < 4; i++) v.push_back(uint8_t(x >> (i * 8))); };
    auto set32 = [](std::vector<uint8_t>& v, size_t at, uint32_t x) { for (int i = 0; i < 4; i++) v[at + i] = uint8_t(x >> (i * 8)); };
    auto set16 = [](std::vector<uint8_t>& v, size_t at, uint32_t x) { v[at] = uint8_t(x); v[at + 1] = uint8_t(x >> 8); };

    std::vector<uint8_t> cd = index->cd;
    for (auto& [name, data] : replaced)
    {
        auto it = index->entries.find(Lower(name));
        if (it == index->entries.end())
            continue;
        const auto& e = it->second;
        const uint8_t* c = &index->cd[e.cdPos];
        const uint16_t nameLen = Le16(c + 28);
        const uint32_t crc = Crc32(data.data(), data.size());
        const uint32_t localOffset = index->cdOffset + uint32_t(tail.size());
        // local header
        put32(tail, 0x04034B50); put16(tail, 10); put16(tail, 0); put16(tail, 0); put16(tail, Le16(c + 12)); put16(tail, Le16(c + 14));
        put32(tail, crc); put32(tail, uint32_t(data.size())); put32(tail, uint32_t(data.size())); put16(tail, nameLen); put16(tail, 0);
        tail.insert(tail.end(), c + 46, c + 46 + nameLen);
        tail.insert(tail.end(), data.begin(), data.end());
        // central directory record: stored, new sizes/crc/offset
        set16(cd, e.cdPos + 8, Le16(c + 8) & ~0x8u);
        set16(cd, e.cdPos + 10, 0);
        set32(cd, e.cdPos + 16, crc);
        set32(cd, e.cdPos + 20, uint32_t(data.size()));
        set32(cd, e.cdPos + 24, uint32_t(data.size()));
        set32(cd, e.cdPos + 42, localOffset);
    }
    const uint32_t newCdOffset = index->cdOffset + uint32_t(tail.size());
    tail.insert(tail.end(), cd.begin(), cd.end());
    put32(tail, 0x06054B50); put16(tail, 0); put16(tail, 0); put16(tail, index->entryCount); put16(tail, index->entryCount);
    put32(tail, uint32_t(cd.size())); put32(tail, newCdOffset); put16(tail, 0);

    FileSystem::SetVirtualTail(zip, index->cdOffset, std::move(tail));
    return true;
}

// =============================================================================================
// ADM ("compiled DAT") files: u32 version, u32 count, {u32 id, u32 chars, UTF-16LE}*, then one block
// {u32 name, u32 propCount, {u32 key, u32 type, value}*, u32 childCount, block*}.
// Value types: 1 int, 2 float, 3 double, 4 uint, 5 string id, 6 bool, 7 int64, 8 translated string id.
// =============================================================================================

namespace
{
    struct AdmReader
    {
        const uint8_t* data;
        size_t size;
        size_t pos = 0;
        std::unordered_map<uint32_t, std::u16string> strings;
        bool ok = true;

        uint32_t U32()
        {
            if (pos + 4 > size) { ok = false; return 0; }
            uint32_t v = Le32(data + pos);
            pos += 4;
            return v;
        }

        // Calls onString(key, value) for every string property of every block.
        template<typename F>
        void Block(F& onString, int depth = 0)
        {
            if (!ok || depth > 64)
            {
                ok = false;
                return;
            }
            U32(); // name
            const uint32_t props = U32();
            for (uint32_t i = 0; i < props && ok; i++)
            {
                const uint32_t key = U32(), type = U32();
                if (type == 7 || type == 3) { pos += 8; continue; }
                const uint32_t v = U32();
                if (type == 5 || type == 8)
                {
                    auto k = strings.find(key), s = strings.find(v);
                    if (k != strings.end() && s != strings.end())
                        onString(k->second, s->second);
                }
            }
            const uint32_t children = U32();
            for (uint32_t i = 0; i < children && ok; i++)
                Block(onString, depth + 1);
        }

        template<typename F>
        bool Parse(F onString)
        {
            U32(); // version
            const uint32_t count = U32();
            for (uint32_t i = 0; i < count && ok; i++)
            {
                const uint32_t id = U32(), chars = U32();
                if (pos + size_t(chars) * 2 > size) { ok = false; break; }
                std::u16string s(chars, u'\0');
                for (uint32_t c = 0; c < chars; c++)
                    s[c] = char16_t(Le16(data + pos + c * 2));
                pos += size_t(chars) * 2;
                strings[id] = std::move(s);
            }
            Block(onString);
            return ok;
        }
    };
}

// Writes an English "translation" table: [TRANSLATIONS] with one [TRANSLATION] {ORIGINAL, TRANSLATION} per pair.
static std::vector<uint8_t> BuildTranslationAdm(const std::vector<std::pair<std::u16string, std::u16string>>& pairs)
{
    std::vector<std::u16string> strings;
    std::unordered_map<std::u16string, uint32_t> ids;
    auto id = [&](const std::u16string& s) -> uint32_t
    {
        auto it = ids.find(s);
        if (it != ids.end())
            return it->second;
        const uint32_t v = 0x50000 + uint32_t(strings.size());
        ids[s] = v;
        strings.push_back(s);
        return v;
    };
    std::vector<uint32_t> body;
    const uint32_t root = id(u"TRANSLATIONS"), tr = id(u"TRANSLATION"), orig = id(u"ORIGINAL");
    body.insert(body.end(), { root, 0u, uint32_t(pairs.size()) });
    for (auto& [o, t] : pairs)
        body.insert(body.end(), { tr, 2u, orig, 5u, id(o), tr, 5u, id(t), 0u });

    std::vector<uint8_t> out;
    auto put32 = [&](uint32_t v) { for (int i = 0; i < 4; i++) out.push_back(uint8_t(v >> (i * 8))); };
    put32(1);
    put32(uint32_t(strings.size()));
    for (size_t i = 0; i < strings.size(); i++)
    {
        put32(0x50000 + uint32_t(i));
        put32(uint32_t(strings[i].size()));
        for (char16_t c : strings[i]) { out.push_back(uint8_t(c)); out.push_back(uint8_t(c >> 8)); }
    }
    for (uint32_t v : body)
        put32(v);
    return out;
}

// =============================================================================================
// Text rules (our own wording)
// =============================================================================================

static std::wstring ToW(const std::u16string& s) { return std::wstring(s.begin(), s.end()); }
static std::u16string ToU16(const std::wstring& s) { std::u16string r; for (wchar_t c : s) r.push_back(char16_t(c)); return r; }

static void ReplaceAll(std::wstring& s, const std::wstring& from, const std::wstring& to)
{
    for (size_t p = s.find(from); p != std::wstring::npos; p = s.find(from, p + to.size()))
        s.replace(p, from.size(), to);
}

// Xbox 360 / Xbox LIVE / storage device wording -> PC wording (most specific first).
static std::wstring PcWording(std::wstring s)
{
    static const std::pair<const wchar_t*, const wchar_t*> exact[] =
    {
        { L"Storage Device", L"Save Folder" },
        { L"Gamertag", L"Player" },
        { L"Gamer Tag", L"Player" },
        { L"Achievement Failed", L"Achievement" },
        { L"Gamer Pic Failed", L"Player Picture" },
    };
    for (auto& [from, to] : exact)
        if (s == from)
            return to;

    static const std::pair<const wchar_t*, const wchar_t*> phrases[] =
    {
        { L"Return to Game Library", L"Quit Game" },
        { L"Set Storage Device", L"PC Settings" }, // Step 8: this Options button opens our PC settings menu
        { L"do not turn off the Xbox 360 console or remove your storage device", L"do not close the game or turn off your PC" },
        { L"Please select a different storage device from the Options menu to save.", L"Please make sure the save folder can be written to." },
        { L"or a different storage device is selected", L"or the save folder is available again" },
        { L"Removing storage device during loading should be avoided. ", L"" },
        { L"A storage device is not selected, full, or is no longer available.", L"The save folder is full or not available." },
        { L"A storage device is not selected or is no longer available.", L"The save folder is not available." },
        { L"if no storage device is selected", L"without a save folder" },
        { L"Please verify that the gamer profile's storage device is available.", L"Please make sure the save folder is available." },
        { L"detected on the device.", L"detected." },
        { L"Sign In Xbox LIVE Enabled Gamer Profile", L"Sign In" },
        { L"Xbox LIVE enabled gamer profile", L"online profile" },
        { L"gamer scores", L"scores" },
        { L"Xbox LIVE", L"online services" },
        { L"Xbox 360", L"PC" },
        { L"gamer profile", L"player profile" },
        { L"Gamer pics", L"Player pictures" },
    };
    for (auto& [from, to] : phrases)
        ReplaceAll(s, from, to);
    if (!s.empty() && s[0] >= L'a' && s[0] <= L'z')
        s[0] = wchar_t(s[0] - L'a' + L'A'); // "online services Disconnected" -> "Online services Disconnected"
    return s;
}

// Xbox button names in hints -> PlayStation names (A Cross, B Circle, X Square, Y Triangle, LB L1, RB R1,
// LT L2, RT R2, Back Create, Start Options, stick buttons L3/R3). Single letters are only replaced
// right after a "press"-type verb (optionally behind a |cAARRGGBB colour code) or before "button".
static std::wstring PlayStationButtons(std::wstring s)
{
    ReplaceAll(s, L"Right Stick Button", L"R3 Button");
    ReplaceAll(s, L"Left Stick Button", L"L3 Button");
    ReplaceAll(s, L"right stick button", L"R3 button");
    ReplaceAll(s, L"left stick button", L"L3 button");

    static const std::wregex shoulder[] =
    {
        std::wregex(L"(^|[^A-Za-z])LB(?![A-Za-z])"), std::wregex(L"(^|[^A-Za-z])RB(?![A-Za-z])"),
        std::wregex(L"(^|[^A-Za-z])LT(?![A-Za-z])"), std::wregex(L"(^|[^A-Za-z])RT(?![A-Za-z])"),
    };
    static const wchar_t* shoulderPs[] = { L"$1L1", L"$1R1", L"$1L2", L"$1R2" };
    for (int i = 0; i < 4; i++)
        s = std::regex_replace(s, shoulder[i], shoulderPs[i]);

    static const std::wstring verb = L"((?:[Pp]ress|[Pp]ressing|PRESS|[Hh]old|[Hh]olding|[Tt]ap|[Cc]lick|[Uu]se) (?:the )?(?:\\|c[0-9A-Fa-f]{8})?)";
    static const std::wregex face[] =
    {
        std::wregex(verb + L"A(?![A-Za-z0-9])"), std::wregex(verb + L"B(?![A-Za-z0-9])"),
        std::wregex(verb + L"X(?![A-Za-z0-9])"), std::wregex(verb + L"Y(?![A-Za-z0-9])"),
        std::wregex(verb + L"(?:START|Start)(?![A-Za-z])"), std::wregex(verb + L"(?:BACK|Back)(?![A-Za-z])"),
    };
    static const wchar_t* facePs[] = { L"$1Cross", L"$1Circle", L"$1Square", L"$1Triangle", L"$1OPTIONS", L"$1CREATE" };
    for (int i = 0; i < 6; i++)
        s = std::regex_replace(s, face[i], facePs[i]);

    static const std::wregex faceButton[] =
    {
        std::wregex(L"(^|[^A-Za-z|])A( [Bb]utton)"), std::wregex(L"(^|[^A-Za-z|])B( [Bb]utton)"),
        std::wregex(L"(^|[^A-Za-z|])X( [Bb]utton)"), std::wregex(L"(^|[^A-Za-z|])Y( [Bb]utton)"),
    };
    static const wchar_t* faceButtonPs[] = { L"$1Cross$2", L"$1Circle$2", L"$1Square$2", L"$1Triangle$2" };
    for (int i = 0; i < 4; i++)
        s = std::regex_replace(s, faceButton[i], faceButtonPs[i]);
    return s;
}

static void WriteFileIfChanged(const std::filesystem::path& path, const std::vector<uint8_t>& data)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    {
        std::ifstream in(path, std::ios::binary);
        if (in)
        {
            std::vector<uint8_t> old((std::istreambuf_iterator<char>(in)), {});
            if (old == data)
                return;
        }
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data.data()), data.size());
}

static void BuildEnglishTable()
{
    const bool pc = Config::PcStrings;
    const bool ps = Config::Buttons == Config::ButtonStyle::PlayStation;

    // Every English string the game translates is a key in the shipped fr/de/es tables.
    std::set<std::u16string> originals;
    for (const char* lang : { "fr", "de", "es" })
    {
        std::vector<uint8_t> data;
        if (!FileSystem::ReadHostFile(Config::GamePath / "translations" / lang / "translation.dat.adm", data))
            continue;
        AdmReader reader{ data.data(), data.size() };
        reader.Parse([&](const std::u16string& key, const std::u16string& value)
        {
            if (key == u"ORIGINAL")
                originals.insert(value);
        });
    }

    std::vector<std::pair<std::u16string, std::u16string>> pairs;
    if (pc || ps)
    {
        for (const auto& o : originals)
        {
            std::wstring s = ToW(o);
            if (pc) s = PcWording(s);
            if (ps) s = PlayStationButtons(s);
            std::u16string t = ToU16(s);
            if (t != o)
                pairs.emplace_back(o, t.empty() ? u" " : t);
        }
    }

    const auto path = Config::UserPath / "game_overlay" / "translations" / "translation.dat.adm";
    WriteFileIfChanged(path, BuildTranslationAdm(pairs));
    LOGFN("[pc] English text table: {} of {} strings changed (pc_strings {}, buttons {}) -> {}", pairs.size(), originals.size(),
        pc, ps ? "playstation" : "xbox", (const char*)path.u8string().c_str());
    for (size_t i = 0; i < pairs.size() && Config::Verbose; i++)
    {
        auto narrow = [](const std::u16string& s) { std::string r; for (char16_t c : s) r.push_back(c < 0x80 ? char(c) : '?'); return r; };
        LOGFN("[pc]   \"{}\" -> \"{}\"", narrow(pairs[i].first).substr(0, 120), narrow(pairs[i].second).substr(0, 120));
    }
}

// =============================================================================================
// Layout patches (CEGUI .uilayout XML from pak.zip)
// =============================================================================================

// Finds the <Window ... Name="name" > element; returns [begin, end) of the whole element.
static bool FindWindow(const std::string& xml, const std::string& name, size_t& begin, size_t& end)
{
    const std::string key = "Name=\"" + name + "\"";
    size_t p = xml.find(key);
    if (p == std::string::npos)
        return false;
    begin = xml.rfind("<Window", p);
    if (begin == std::string::npos)
        return false;
    int depth = 0;
    size_t q = begin;
    while (q < xml.size())
    {
        size_t open = xml.find("<Window", q), close = xml.find("</Window>", q);
        if (close == std::string::npos)
            return false;
        if (open != std::string::npos && open < close)
        {
            depth++;
            q = open + 7;
        }
        else
        {
            depth--;
            q = close + 9;
            if (depth == 0)
            {
                end = q;
                return true;
            }
        }
    }
    return false;
}

// The first UnifiedAreaRect property of a window (its own rectangle).
static bool WindowRect(const std::string& xml, const std::string& name, size_t& valueBegin, size_t& valueEnd)
{
    size_t b, e;
    if (!FindWindow(xml, name, b, e))
        return false;
    const std::string key = "<Property Name=\"UnifiedAreaRect\" Value=\"";
    size_t p = xml.find(key, b);
    if (p == std::string::npos || p > e)
        return false;
    valueBegin = p + key.size();
    valueEnd = xml.find('"', valueBegin);
    return valueEnd != std::string::npos;
}

// Removes the windows in `remove` and gives the buttons in `slots` (top to bottom, the removed ones
// included) the rectangles in order, so the remaining buttons close the gap.
static int RemoveButtons(std::string& xml, const std::vector<std::string>& slots, const std::vector<std::string>& remove)
{
    std::vector<std::string> rects;
    for (auto& n : slots)
    {
        size_t b, e;
        if (!WindowRect(xml, n, b, e))
            return -1;
        rects.push_back(xml.substr(b, e - b));
    }
    int removed = 0;
    for (auto& n : remove)
    {
        size_t b, e;
        if (FindWindow(xml, n, b, e))
        {
            // also drop the indentation/newline before the element
            while (b > 0 && (xml[b - 1] == ' ' || xml[b - 1] == '\t')) b--;
            if (b > 0 && xml[b - 1] == '\n') b--;
            if (b > 0 && xml[b - 1] == '\r') b--;
            xml.erase(b, e - b);
            removed++;
        }
    }
    size_t slot = 0;
    for (auto& n : slots)
    {
        if (std::find(remove.begin(), remove.end(), n) != remove.end())
            continue;
        size_t b, e;
        if (WindowRect(xml, n, b, e))
            xml.replace(b, e - b, rects[slot]);
        slot++;
    }
    return removed;
}

// Hides a window the game's code looks up by name (it must stay in the layout).
static bool HideWindow(std::string& xml, const std::string& name)
{
    size_t b, e;
    if (!FindWindow(xml, name, b, e))
        return false;
    size_t tagEnd = xml.find('>', b);
    if (tagEnd == std::string::npos)
        return false;
    xml.insert(tagEnd + 1, "\n<Property Name=\"Visible\" Value=\"False\" /><Property Name=\"Disabled\" Value=\"True\" />");
    return true;
}

static void PatchLayouts()
{
    if (!Config::PcStrings)
        return; // original layouts
    const auto pak = Config::GamePath / "pak.zip";
    std::map<std::string, std::vector<uint8_t>> replaced;
    struct Patch { const char* file; std::vector<std::string> slots, remove, hide; };
    const Patch patches[] =
    {
        // Title menu: Leaderboards need Xbox LIVE. (Step 9b: Achievements is back - local achievements,
        // ui/achievements.cpp - so only Leaderboards is removed.)
        { "mainmenu.uilayout", { "Achievements", "Leaderboards", "Help", "i_415", "UnlockFullGame", "ExitGame" }, { "Leaderboards" }, {} },
        // Pause menu: same (i_404 = Achievements stays).
        { "optionsmenu.uilayout", { "i_416", "i_414", "i_404", "Leaderboards", "i_406", "UnlockFullGame" }, { "Leaderboards" }, {} },
        // Options: "Set Storage Device" is no longer hidden (Step 8): renamed "PC Settings", it opens our
        // PC settings menu (the game calls XamShowDeviceSelectorUI for it). Saves always go to the user folder.
    };

    for (const auto& patch : patches)
    {
        std::vector<uint8_t> data;
        if (!PcOverrides::ReadZipEntry(pak, std::string("media/UI/") + patch.file, data))
        {
            LOGFN_WARNING("[pc] {} not found in pak.zip", patch.file);
            continue;
        }
        std::string xml(data.begin(), data.end());
        int removed = 0, hidden = 0;
        if (!patch.slots.empty())
            removed = RemoveButtons(xml, patch.slots, patch.remove);
        for (auto& h : patch.hide)
            hidden += HideWindow(xml, h) ? 1 : 0;
        replaced[std::string("media/UI/") + patch.file] = std::vector<uint8_t>(xml.begin(), xml.end());
        LOGFN("[pc] layout {}: {} buttons removed, {} hidden", patch.file, removed, hidden);
    }
    if (!replaced.empty())
        LOGFN("[pc] pak.zip overlay with {} patched layouts: {}", replaced.size(), OverlayZipEntries(pak, replaced) ? "active" : "FAILED");
}

void PcOverrides::Apply()
{
    if (Config::Language != 1)
    {
        LOGFN("[pc] language {} is not English: text overrides skipped", Config::Language);
    }
    else
    {
        try
        {
            BuildEnglishTable();
        }
        catch (const std::exception& e)
        {
            LOGFN_ERROR("[pc] building the English text table failed: {}", e.what());
        }
    }
    PatchLayouts();
}
