// Step 36 - shareable build: turns the player's own game copy into Torchlight.pak. See game_import.h.
#include <stdafx.h>
#include "game_import.h"
#include <user/config.h>
#include <user/pc_overrides.h>
#include <kernel/io/file_system.h>
#include <os/logger.h>
#include <os/process.h>
#include <TinySHA1.hpp>
#include <stb_image.h>
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#include <stb_image_write.h>

namespace fs = std::filesystem;

namespace
{
    // The exact game this build was recompiled from: Torchlight (XBLA), title ID 58410A7E.
    const uint32_t kTitleId = 0x58410A7E;
    const char* kXexSha1 = "EB8BCADC0CE3053D787CD39CD33B1CE071918831";
    const char* kToolsMagic = "TLTOOLS1";
    const char* kModel = "realesrgan-x4plus-anime";

    std::string U8(const fs::path& p) { return (const char*)p.u8string().c_str(); }

    std::string Sha1Hex(const uint8_t* data, size_t size)
    {
        sha1::SHA1 s;
        s.processBytes(data, size);
        uint32_t d[5];
        s.finalize(d);
        return fmt::format("{:08X}{:08X}{:08X}{:08X}{:08X}", d[0], d[1], d[2], d[3], d[4]);
    }

    void Sha1Bytes(const uint8_t* data, size_t size, uint8_t out[20])
    {
        sha1::SHA1 s;
        s.processBytes(data, size);
        uint32_t d[5];
        s.finalize(d);
        for (int i = 0; i < 5; i++)
            for (int k = 0; k < 4; k++)
                out[i * 4 + k] = uint8_t(d[i] >> (24 - 8 * k));
    }

    uint32_t Be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
    uint32_t U24le(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16); }
    uint32_t U24be(const uint8_t* p) { return (p[0] << 16) | (p[1] << 8) | p[2]; }

    // --- STFS (LIVE / PIRS / CON) package reader, port of tools/stfs_extract.py (read-only, every block
    // is checked against the package's SHA-1 hash table) ---------------------------------------------
    struct Stfs
    {
        FILE* f = nullptr;
        uint32_t titleId = 0, headerSize = 0;
        uint32_t ftBlockCount = 0, ftBlock = 0;
        int sex = 0, step0 = 0xAB;
        uint64_t firstHash = 0;
        uint64_t hashFail = 0;

        ~Stfs() { if (f) fclose(f); }

        bool Open(const fs::path& path)
        {
            f = _wfopen(path.wstring().c_str(), L"rb");
            if (!f)
                return false;
            std::vector<uint8_t> h(0xA000);
            if (fread(h.data(), 1, h.size(), f) != h.size())
                return false;
            if (memcmp(h.data(), "LIVE", 4) && memcmp(h.data(), "PIRS", 4) && memcmp(h.data(), "CON ", 4))
                return false;
            headerSize = Be32(&h[0x340]);
            titleId = Be32(&h[0x360]);
            const size_t vd = 0x379;
            const uint8_t blockSep = h[vd + 2];
            ftBlockCount = h[vd + 3] | (h[vd + 4] << 8);
            ftBlock = U24le(&h[vd + 5]);
            sex = (~blockSep) & 1;
            step0 = sex == 0 ? 0xAB : 0xAC;
            firstHash = (uint64_t(headerSize) + 0xFFF) & ~uint64_t(0xFFF);
            return true;
        }

        uint64_t DataBlock(uint64_t n) const
        {
            const uint64_t r = (((n + 0xAA) / 0xAA) << sex) + n;
            if (n < 0xAA)
                return r;
            if (n < 0x70E4)
                return r + (((n + 0x70E4) / 0x70E4) << sex);
            return (1ull << sex) + r + (((n + 0x70E4) / 0x70E4) << sex);
        }

        uint64_t Level0HashBlock(uint64_t n) const
        {
            if (n < 0xAA)
                return 0;
            uint64_t num = (n / 0xAA) * step0;
            num += ((n / 0x70E4) + 1) << sex;
            if (n / 0x70E4 == 0)
                return num;
            return num + (1ull << sex);
        }

        // reads block n into out (4096 bytes); returns the next block of its chain
        uint32_t Block(uint64_t n, uint8_t* out)
        {
            memset(out, 0, 0x1000);
            _fseeki64(f, int64_t(firstHash + (DataBlock(n) << 12)), SEEK_SET);
            fread(out, 1, 0x1000, f);
            uint8_t e[0x18] = {};
            _fseeki64(f, int64_t(firstHash + (Level0HashBlock(n) << 12) + (n % 0xAA) * 0x18), SEEK_SET);
            fread(e, 1, sizeof(e), f);
            uint8_t sha[20];
            Sha1Bytes(out, 0x1000, sha);
            if (memcmp(sha, e, 20) != 0)
                hashFail++;
            return U24be(e + 21);
        }

        struct Entry { std::string path; bool dir; bool consecutive; uint32_t blocks, start, size; };

        std::vector<Entry> FileTable()
        {
            std::vector<uint8_t> raw(size_t(ftBlockCount) * 0x1000);
            uint32_t n = ftBlock;
            for (uint32_t i = 0; i < ftBlockCount; i++)
                n = Block(n, &raw[size_t(i) * 0x1000]);
            struct Raw { std::string name; int parent; Entry e; };
            std::map<int, Raw> byIndex;
            for (size_t i = 0; i + 0x40 <= raw.size(); i += 0x40)
            {
                const uint8_t* e = &raw[i];
                const uint8_t flags = e[0x28];
                if ((flags & 0x3F) == 0)
                    continue;
                Raw r;
                r.name.assign(reinterpret_cast<const char*>(e), flags & 0x3F);
                r.parent = int16_t((e[0x32] << 8) | e[0x33]);
                r.e = { {}, bool(flags & 0x80), bool(flags & 0x40), U24le(e + 0x29), U24le(e + 0x2F), Be32(e + 0x34) };
                byIndex[int(i / 0x40)] = r;
            }
            std::vector<Entry> out;
            for (auto& [index, r] : byIndex)
            {
                std::string path = r.name;
                for (int p = r.parent, guard = 0; p != -1 && byIndex.count(p) && guard < 64; p = byIndex[p].parent, guard++)
                    path = byIndex[p].name + "/" + path;
                r.e.path = path;
                out.push_back(r.e);
            }
            return out;
        }
    };

    bool LooksLikePackage(const fs::path& p)
    {
        std::error_code ec;
        if (fs::file_size(p, ec) < 0xA000)
            return false;
        FILE* f = _wfopen(p.wstring().c_str(), L"rb");
        if (!f)
            return false;
        uint8_t h[0x364] = {};
        const bool ok = fread(h, 1, sizeof(h), f) == sizeof(h)
            && (!memcmp(h, "LIVE", 4) || !memcmp(h, "PIRS", 4) || !memcmp(h, "CON ", 4)) && Be32(&h[0x360]) == kTitleId;
        fclose(f);
        return ok;
    }

    // --- DXT1 / DXT3 decoding (the UI textures, no mip maps) -----------------------------------------
    void Color565(uint16_t c, uint8_t out[3])
    {
        out[0] = uint8_t(((c >> 11) & 31) * 255 / 31);
        out[1] = uint8_t(((c >> 5) & 63) * 255 / 63);
        out[2] = uint8_t((c & 31) * 255 / 31);
    }

    bool DecodeDdsImpl(const std::vector<uint8_t>& dds, int& w, int& h, std::vector<uint8_t>& rgba)
    {
        if (dds.size() < 128 || memcmp(dds.data(), "DDS ", 4) != 0)
            return false;
        uint32_t hh, ww, flags;
        memcpy(&hh, &dds[12], 4);
        memcpy(&ww, &dds[16], 4);
        memcpy(&flags, &dds[80], 4);
        const bool dxt1 = memcmp(&dds[84], "DXT1", 4) == 0, dxt3 = memcmp(&dds[84], "DXT3", 4) == 0;
        if (!(flags & 4) || !(dxt1 || dxt3) || ww == 0 || hh == 0 || ww > 8192 || hh > 8192)
            return false;
        w = int(ww);
        h = int(hh);
        const size_t blockBytes = dxt1 ? 8 : 16;
        const size_t bw = (ww + 3) / 4, bh = (hh + 3) / 4;
        if (dds.size() < 128 + bw * bh * blockBytes)
            return false;
        rgba.assign(size_t(w) * h * 4, 0);
        const uint8_t* p = &dds[128];
        for (size_t by = 0; by < bh; by++)
            for (size_t bx = 0; bx < bw; bx++, p += blockBytes)
            {
                const uint8_t* alpha = dxt3 ? p : nullptr;
                const uint8_t* c = dxt3 ? p + 8 : p;
                const uint16_t c0 = uint16_t(c[0] | (c[1] << 8)), c1 = uint16_t(c[2] | (c[3] << 8));
                uint8_t pal[4][4];
                Color565(c0, pal[0]);
                Color565(c1, pal[1]);
                pal[0][3] = pal[1][3] = 255;
                if (c0 > c1 || dxt3)
                {
                    for (int k = 0; k < 3; k++)
                    {
                        pal[2][k] = uint8_t((2 * pal[0][k] + pal[1][k]) / 3);
                        pal[3][k] = uint8_t((pal[0][k] + 2 * pal[1][k]) / 3);
                    }
                    pal[2][3] = pal[3][3] = 255;
                }
                else
                {
                    for (int k = 0; k < 3; k++)
                        pal[2][k] = uint8_t((pal[0][k] + pal[1][k]) / 2);
                    pal[2][3] = 255;
                    pal[3][0] = pal[3][1] = pal[3][2] = pal[3][3] = 0;
                }
                const uint32_t bits = uint32_t(c[4]) | (uint32_t(c[5]) << 8) | (uint32_t(c[6]) << 16) | (uint32_t(c[7]) << 24);
                for (int py = 0; py < 4; py++)
                    for (int px = 0; px < 4; px++)
                    {
                        const size_t x = bx * 4 + px, y = by * 4 + py;
                        if (x >= ww || y >= hh)
                            continue;
                        const int i = py * 4 + px;
                        uint8_t* d = &rgba[(y * ww + x) * 4];
                        memcpy(d, pal[(bits >> (2 * i)) & 3], 4);
                        if (alpha)
                        {
                            const uint8_t a4 = (alpha[i / 2] >> ((i & 1) * 4)) & 15;
                            d[3] = uint8_t(a4 * 17);
                        }
                    }
            }
        return true;
    }

    bool WritePng(const fs::path& path, int w, int h, int comp, const uint8_t* data)
    {
        std::vector<uint8_t> out;
        stbi_write_png_to_func([](void* ctx, void* d, int n) {
            auto* v = static_cast<std::vector<uint8_t>*>(ctx);
            v->insert(v->end(), static_cast<uint8_t*>(d), static_cast<uint8_t*>(d) + n);
        }, &out, w, h, comp, data, w * comp);
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
        return !out.empty() && bool(f);
    }

    bool ReadFile(const fs::path& path, std::vector<uint8_t>& out)
    {
        std::ifstream f(path, std::ios::binary);
        if (!f)
            return false;
        out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        return true;
    }

    // --- payload of files appended to an exe (same layout as the Setup exe, Step 33) -------------------
    struct PayloadFile { std::string name; uint64_t offset = 0, size = 0; };

    bool ReadPayload(const fs::path& exe, const char* magic, std::vector<PayloadFile>& files)
    {
        files.clear();
        FILE* fp = _wfopen(exe.wstring().c_str(), L"rb");
        if (!fp)
            return false;
        uint8_t footer[24] = {};
        bool ok = _fseeki64(fp, -24, SEEK_END) == 0 && fread(footer, 1, 24, fp) == 24 && memcmp(footer + 16, magic, 8) == 0;
        std::vector<uint8_t> index;
        if (ok)
        {
            uint64_t offset = 0;
            uint32_t size = 0;
            memcpy(&offset, footer, 8);
            memcpy(&size, footer + 8, 4);
            index.resize(size);
            ok = size >= 4 && size < (16u << 20) && _fseeki64(fp, int64_t(offset), SEEK_SET) == 0 && fread(index.data(), 1, size, fp) == size;
        }
        fclose(fp);
        if (!ok)
            return false;
        size_t p = 0;
        auto take = [&](void* dst, size_t n) { if (p + n > index.size()) return false; memcpy(dst, &index[p], n); p += n; return true; };
        uint32_t count = 0;
        take(&count, 4);
        for (uint32_t i = 0; i < count; i++)
        {
            uint16_t len = 0;
            PayloadFile f;
            if (!take(&len, 2) || p + len > index.size())
                return false;
            f.name.assign(reinterpret_cast<const char*>(&index[p]), len);
            p += len;
            if (!take(&f.offset, 8) || !take(&f.size, 8))
                return false;
            files.push_back(std::move(f));
        }
        return !files.empty();
    }

    // copies `exe` to `out` and appends `files` (name inside the payload, source path)
    bool WriteWithPayload(const fs::path& exe, const fs::path& out, const std::vector<std::pair<std::string, fs::path>>& files, const char* magic)
    {
        FILE* o = _wfopen(out.wstring().c_str(), L"wb");
        if (!o)
            return false;
        std::vector<uint8_t> buffer(4 << 20);
        uint64_t written = 0;
        auto append = [&](const fs::path& src) -> bool
        {
            FILE* in = _wfopen(src.wstring().c_str(), L"rb");
            if (!in)
                return false;
            size_t n;
            while ((n = fread(buffer.data(), 1, buffer.size(), in)) > 0)
            {
                if (fwrite(buffer.data(), 1, n, o) != n) { fclose(in); return false; }
                written += n;
            }
            fclose(in);
            return true;
        };
        bool ok = append(exe);
        std::vector<PayloadFile> index;
        std::error_code ec;
        for (auto& [name, src] : files)
        {
            if (!ok) break;
            PayloadFile f{ name, written, fs::file_size(src, ec) };
            ok = append(src);
            index.push_back(f);
        }
        if (ok)
        {
            std::vector<uint8_t> data(4);
            const uint32_t count = uint32_t(index.size());
            memcpy(data.data(), &count, 4);
            for (auto& f : index)
            {
                const uint16_t len = uint16_t(f.name.size());
                data.insert(data.end(), reinterpret_cast<const uint8_t*>(&len), reinterpret_cast<const uint8_t*>(&len) + 2);
                data.insert(data.end(), f.name.begin(), f.name.end());
                data.insert(data.end(), reinterpret_cast<const uint8_t*>(&f.offset), reinterpret_cast<const uint8_t*>(&f.offset) + 8);
                data.insert(data.end(), reinterpret_cast<const uint8_t*>(&f.size), reinterpret_cast<const uint8_t*>(&f.size) + 8);
            }
            uint8_t footer[24];
            const uint64_t indexOffset = written;
            const uint32_t indexSize = uint32_t(data.size()), version = 1;
            memcpy(footer, &indexOffset, 8);
            memcpy(footer + 8, &indexSize, 4);
            memcpy(footer + 12, &version, 4);
            memcpy(footer + 16, magic, 8);
            ok = fwrite(data.data(), 1, data.size(), o) == data.size() && fwrite(footer, 1, 24, o) == 24;
        }
        return fclose(o) == 0 && ok;
    }

    bool ExtractPayload(const fs::path& exe, const std::vector<PayloadFile>& files, const fs::path& dir)
    {
        FILE* in = _wfopen(exe.wstring().c_str(), L"rb");
        if (!in)
            return false;
        std::vector<uint8_t> buffer;
        bool ok = true;
        std::error_code ec;
        for (const auto& f : files)
        {
            const fs::path dst = dir / fs::u8path(f.name);
            fs::create_directories(dst.parent_path(), ec);
            buffer.resize(size_t(f.size));
            ok = _fseeki64(in, int64_t(f.offset), SEEK_SET) == 0 && fread(buffer.data(), 1, buffer.size(), in) == buffer.size();
            if (ok)
            {
                std::ofstream o(dst, std::ios::binary | std::ios::trunc);
                o.write(reinterpret_cast<const char*>(buffer.data()), std::streamsize(buffer.size()));
                ok = bool(o);
            }
            if (!ok)
                break;
        }
        fclose(in);
        return ok;
    }

    // runs a program without a window and waits; onWait is called every 200 ms
    int RunHidden(const fs::path& exe, const std::wstring& args, const std::function<void()>& onWait)
    {
        std::wstring cmd = L"\"" + exe.wstring() + L"\" " + args;
        STARTUPINFOW si{ sizeof(si) };
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(exe.wstring().c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, exe.parent_path().wstring().c_str(), &si, &pi))
            return -1;
        CloseHandle(pi.hThread);
        DWORD code = 1;
        for (int waited = 0; WaitForSingleObject(pi.hProcess, 200) == WAIT_TIMEOUT; waited += 200)
        {
            if (onWait) onWait();
            if (waited > 20 * 60 * 1000) // 20 minutes: give up (the game works without the sharp images)
            {
                TerminateProcess(pi.hProcess, 1);
                break;
            }
        }
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        return int(code);
    }
}

bool GameImport::DecodeDds(const std::vector<uint8_t>& dds, int& w, int& h, std::vector<uint8_t>& rgba)
{
    return DecodeDdsImpl(dds, w, h, rgba);
}

fs::path GameImport::PreviewZip(const Source& source)
{
    // Step 38: pak.zip of the player's copy, for the art and fonts of the first-start window
    std::error_code ec;
    if (source.kind == SourceKind::Folder)
        return source.path / "pak.zip";
    if (source.kind != SourceKind::Package)
        return {};
    Stfs s;
    if (!s.Open(source.path) || s.titleId != kTitleId)
        return {};
    const fs::path dir = fs::temp_directory_path(ec) / "Torchlight Recompiled Preview";
    const fs::path out = dir / "pak.zip";
    for (const auto& e : s.FileTable())
    {
        if (e.dir || e.path != "pak.zip")
            continue;
        if (fs::exists(out, ec) && fs::file_size(out, ec) == e.size)
            return out;
        fs::create_directories(dir, ec);
        const fs::path tmp = fs::path(out).concat(".tmp");
        {
            std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
            std::vector<uint8_t> block(0x1000);
            uint64_t left = e.size;
            uint32_t n = e.start;
            for (uint32_t b = 0; b < e.blocks && left > 0; b++)
            {
                const uint32_t next = s.Block(n, block.data());
                const size_t take = size_t(std::min<uint64_t>(left, 0x1000));
                o.write(reinterpret_cast<const char*>(block.data()), std::streamsize(take));
                left -= take;
                n = e.consecutive ? n + 1 : next;
            }
            if (!o)
                return {};
        }
        fs::rename(tmp, out, ec);
        LOGFN("[import] preview: pak.zip unpacked for the window art ({} MB)", e.size >> 20);
        return ec ? fs::path() : out;
    }
    return {};
}

void GameImport::ClearPreview()
{
    std::error_code ec;
    fs::remove_all(fs::temp_directory_path(ec) / "Torchlight Recompiled Preview", ec); // our own temporary copy
}
bool GameImport::Needed(const fs::path& exeRoot)
{
    std::error_code ec;
    return fs::is_directory(InputFolder(exeRoot), ec) && !fs::exists(exeRoot / "Torchlight.pak", ec);
}

fs::path GameImport::InputFolder(const fs::path& exeRoot)
{
    return exeRoot / "game";
}

GameImport::Source GameImport::Find(const fs::path& exeRoot)
{
    Source result;
    std::error_code ec;
    const fs::path root = InputFolder(exeRoot);
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
    {
        if (it.depth() > 6)
        {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_directory(ec))
        {
            if (fs::exists(it->path() / "default.xex", ec) && fs::exists(it->path() / "pak.zip", ec))
                return { SourceKind::Folder, it->path() };
        }
        else if (it->is_regular_file(ec) && LooksLikePackage(it->path()))
            result = { SourceKind::Package, it->path() };
    }
    if (result.kind == SourceKind::None && fs::exists(root / "default.xex", ec) && fs::exists(root / "pak.zip", ec))
        result = { SourceKind::Folder, root };
    return result;
}

bool GameImport::Run(const fs::path& exeRoot, const Source& source, const ProgressFn& progress, std::string& error)
{
    std::error_code ec;
    const fs::path work = fs::temp_directory_path(ec) / "Torchlight Recompiled Import";
    fs::remove_all(work, ec); // our own leftovers from an earlier, interrupted import
    fs::create_directories(work, ec);
    fs::path game = source.path;
    LOGFN("[import] source {} ({})", U8(source.path), source.kind == SourceKind::Package ? "package" : "folder");

    // 1. unpack the package (0 - 30 %)
    if (source.kind == SourceKind::Package)
    {
        Stfs s;
        if (!s.Open(source.path) || s.titleId != kTitleId)
        {
            error = "That file is not a Torchlight package.";
            return false;
        }
        const auto entries = s.FileTable();
        uint64_t total = 0, done = 0;
        for (auto& e : entries) if (!e.dir) total += e.size;
        game = work / "game";
        std::vector<uint8_t> block(0x1000);
        int lastPercent = -5;
        for (const auto& e : entries)
        {
            const fs::path dst = game / fs::u8path(e.path);
            if (e.dir)
            {
                fs::create_directories(dst, ec);
                continue;
            }
            fs::create_directories(dst.parent_path(), ec);
            std::ofstream out(dst, std::ios::binary | std::ios::trunc);
            uint64_t left = e.size;
            uint32_t n = e.start;
            for (uint32_t b = 0; b < e.blocks && left > 0; b++)
            {
                const uint32_t next = s.Block(n, block.data());
                const size_t take = size_t(std::min<uint64_t>(left, 0x1000));
                out.write(reinterpret_cast<const char*>(block.data()), std::streamsize(take));
                left -= take;
                done += take;
                n = e.consecutive ? n + 1 : next;
            }
            if (!out)
            {
                error = "Could not unpack the game (is the disk full?).";
                return false;
            }
            const int percent = int(done * 100 / std::max<uint64_t>(1, total));
            if (percent >= lastPercent + 5)
            {
                lastPercent = percent - percent % 5;
                LOGFN("[import] unpacking {}%", lastPercent);
            }
            progress(0.3f * float(done) / float(std::max<uint64_t>(1, total)), "Unpacking " + e.path);
        }
        if (s.hashFail)
        {
            error = fmt::format("The package is damaged ({} blocks failed their check). Copy it from your console again.", s.hashFail);
            return false;
        }
        LOGFN("[import] {} files unpacked, all blocks passed their hash check", entries.size());
    }

    // 2. the exact version this build was made from
    progress(0.3f, "Checking the game version");
    {
        std::vector<uint8_t> xex;
        if (!ReadFile(game / "default.xex", xex) || !fs::exists(game / "pak.zip", ec))
        {
            error = "default.xex or pak.zip is missing from the game files.";
            return false;
        }
        const std::string sha = Sha1Hex(xex.data(), xex.size());
        LOGFN("[import] default.xex SHA-1 {}", sha);
        if (sha != kXexSha1)
        {
            error = "This is a different version of Torchlight than the one this build was made from (the Xbox Live Arcade release, title ID 58410A7E).";
            return false;
        }
    }

    // 3. AI-upscaled UI images (30 - 85 %); skipped (with a log line) if the upscaler cannot run
    const fs::path hires = work / "hires";
    fs::create_directories(hires, ec);
    {
        // 2026-11-30: the upscaler ships as plain files in tools\upscaler next to the exe (an exe carrying
        // another exe inside it gets flagged by antivirus programs). Older builds appended it to the exe
        // (magic TLTOOLS1); that is still read as a fallback.
        std::vector<PayloadFile> tools;
        fs::path upscaler = exeRoot / "tools" / "upscaler";
        const fs::path in = work / "in", out = work / "out";
        fs::create_directories(in, ec);
        fs::create_directories(out, ec);
        bool haveUpscaler = fs::exists(upscaler / "realesrgan-ncnn-vulkan.exe", ec) &&
            fs::exists(upscaler / "models" / (std::string(kModel) + ".bin"), ec);
        if (haveUpscaler)
            LOGFN("[import] upscaler: {}", U8(upscaler));
        else
        {
            upscaler = work / "upscaler";
            haveUpscaler = ReadPayload(os::process::GetExecutablePath(), kToolsMagic, tools) && ExtractPayload(os::process::GetExecutablePath(), tools, upscaler);
        }
        if (!haveUpscaler)
            LOGN_WARNING("[import] no upscaler in tools\\upscaler: the original UI images are used");
        else
        {
            progress(0.32f, "Preparing the images");
            const auto names = PcOverrides::ListZipEntries(game / "pak.zip", "media/ui/");
            struct Item { std::string hash; bool alpha; };
            std::vector<Item> items;
            for (const auto& name : names)
            {
                if (!name.ends_with(".dds"))
                    continue;
                std::vector<uint8_t> dds, rgba;
                int w = 0, h = 0;
                if (!PcOverrides::ReadZipEntry(game / "pak.zip", name, dds) || !DecodeDdsImpl(dds, w, h, rgba))
                    continue;
                uint64_t hash = 0xCBF29CE484222325ull;
                for (uint8_t b : dds)
                    hash = (hash ^ b) * 0x100000001B3ull;
                const std::string id = fmt::format("{:016X}", hash);
                std::vector<uint8_t> rgb(size_t(w) * h * 3), a(size_t(w) * h * 3);
                bool hasAlpha = false;
                for (size_t i = 0; i < size_t(w) * h; i++)
                {
                    memcpy(&rgb[i * 3], &rgba[i * 4], 3);
                    a[i * 3] = a[i * 3 + 1] = a[i * 3 + 2] = rgba[i * 4 + 3];
                    hasAlpha |= rgba[i * 4 + 3] != 255;
                }
                WritePng(in / (id + ".png"), w, h, 3, rgb.data());
                if (hasAlpha)
                    WritePng(in / (id + "_a.png"), w, h, 3, a.data());
                items.push_back({ id, hasAlpha });
            }
            size_t expected = 0;
            for (auto& i : items) expected += i.alpha ? 2 : 1;
            LOGFN("[import] upscaling {} images ({} passes) with {}", items.size(), expected, kModel);
            progress(0.35f, "Making sharp images (AI upscaling on your graphics card)");
            int lastPercent = -5;
            const int code = RunHidden(upscaler / "realesrgan-ncnn-vulkan.exe",
                L"-i \"" + in.wstring() + L"\" -o \"" + out.wstring() + L"\" -n " + std::wstring(kModel, kModel + strlen(kModel)) +
                L" -s 4 -f png -m \"" + (upscaler / "models").wstring() + L"\"",
                [&] {
                    size_t n = 0;
                    std::error_code e;
                    for (auto& f : fs::directory_iterator(out, e)) { (void)f; n++; }
                    const float part = expected ? float(n) / float(expected) : 1.0f;
                    const int percent = int(part * 100);
                    if (percent >= lastPercent + 5)
                    {
                        lastPercent = percent - percent % 5;
                        LOGFN("[import] upscaling {}%", lastPercent);
                    }
                    progress(0.35f + 0.5f * part, fmt::format("Making sharp images ({} of {})", std::min(n, expected), expected));
                });
            LOGFN("[import] upscaler exit code {}", code);
            int made = 0;
            for (const auto& item : items)
            {
                int w = 0, h = 0, c = 0, wa = 0, ha = 0;
                std::vector<uint8_t> file;
                if (!ReadFile(out / (item.hash + ".png"), file))
                    continue;
                stbi_uc* rgb = stbi_load_from_memory(file.data(), int(file.size()), &w, &h, &c, 4);
                if (!rgb)
                    continue;
                if (item.alpha && ReadFile(out / (item.hash + "_a.png"), file))
                    if (stbi_uc* a = stbi_load_from_memory(file.data(), int(file.size()), &wa, &ha, &c, 1))
                    {
                        if (wa == w && ha == h)
                            for (size_t i = 0; i < size_t(w) * h; i++)
                                rgb[i * 4 + 3] = a[i];
                        stbi_image_free(a);
                    }
                if (WritePng(hires / (item.hash + ".png"), w, h, 4, rgb))
                    made++;
                stbi_image_free(rgb);
            }
            LOGFN("[import] {} of {} sharp images made", made, items.size());
        }
    }

    // 4. the encrypted game pak (85 - 100 %)
    progress(0.86f, "Packing the game data");
    std::vector<std::pair<fs::path, std::string>> sources = { { game, "." } };
    if (!fs::is_empty(hires, ec))
        sources.push_back({ hires, "hires" });
    if (!FileSystem::BuildPak(exeRoot / "Torchlight.pak", sources))
    {
        error = "Could not write Torchlight.pak next to the game (is the disk full, or the folder read-only?).";
        return false;
    }
    progress(1.0f, "Done");
    fs::remove_all(work, ec); // our temporary files only
    LOGN("[import] Torchlight.pak written");
    return true;
}

bool GameImport::MakeShareable(const fs::path& out, const fs::path& release, const fs::path& readme, bool withCover)
{
    std::error_code ec;
    // (the project folder from TL_ROOT, else the current folder: no folder path is built into the program)
    const char* rootEnv = getenv("TL_ROOT");
    const fs::path root = rootEnv && *rootEnv ? fs::path(rootEnv) : fs::current_path(ec);
    const fs::path tools = root / "tools" / "realesrgan" / "bin";
    const std::vector<std::pair<std::string, fs::path>> upscaler = {
        { "realesrgan-ncnn-vulkan.exe", tools / "realesrgan-ncnn-vulkan.exe" },
        { "vcomp140.dll", tools / "vcomp140.dll" },
        { std::string("models/") + kModel + ".bin", tools / "models" / (std::string(kModel) + ".bin") },
        { std::string("models/") + kModel + ".param", tools / "models" / (std::string(kModel) + ".param") } };
    for (auto& [name, p] : upscaler)
        if (!fs::exists(p, ec)) { printf("missing %s\n", U8(p).c_str()); return false; }
    fs::create_directories(out / "game", ec);
    // 2026-11-30: the exe is copied as it is; the upscaler goes next to it in tools\upscaler (not inside the exe)
    bool ok = fs::copy_file(release / "TorchlightRecomp.exe", out / "TorchlightRecomp.exe", fs::copy_options::overwrite_existing, ec);
    for (auto& [name, p] : upscaler)
    {
        const fs::path dst = out / "tools" / "upscaler" / fs::u8path(name);
        fs::create_directories(dst.parent_path(), ec);
        ok = ok && fs::copy_file(p, dst, fs::copy_options::overwrite_existing, ec);
    }
    for (const char* f : { "Settings.exe", "dxcompiler.dll" })
        ok = ok && fs::copy_file(release / f, out / f, fs::copy_options::overwrite_existing, ec);
    ok = ok && fs::copy_file(readme, out / "README.txt", fs::copy_options::overwrite_existing, ec);
    // Step 44: the author's cover picture (builds/launcher_art/cover.png) for the window of the shareable build (the author's choice)
    // Step 45: only the private copy gets it (--with-cover); the one the author shares keeps the embers
    if (const fs::path cover = root / "builds" / "launcher_art" / "cover.png"; withCover && fs::exists(cover, ec))
        ok = ok && fs::copy_file(cover, out / "game" / "cover.png", fs::copy_options::overwrite_existing, ec);
    {
        std::ofstream t(out / "game" / "PUT YOUR GAME HERE.txt", std::ios::trunc);
        t << "Put your own copy of Torchlight (Xbox 360, Xbox Live Arcade) in this folder, then start\r\n"
             "Settings.exe or TorchlightRecomp.exe. See README.txt.\r\n";
    }
    LOGFN("[import] shareable folder {} {}", U8(out), ok ? "written" : "FAILED");
    printf("Report: shareable folder %s %s\n", U8(out).c_str(), ok ? "written" : "FAILED");
    return ok;
}
