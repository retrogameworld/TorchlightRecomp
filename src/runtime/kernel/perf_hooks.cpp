#include <stdafx.h>
#include <kernel/function.h>
#include <os/logger.h>
#include <os/perf.h>
#include <user/config.h>

// Step 9a - guest-side loading delays that only made sense on the console.
//
// sub_82344EE0(this, bool begin) is called by the zone-change code around the loading screen. With
// begin = true it stores the current time (sub_821F8EE0, milliseconds) at this+6332; with begin =
// false it pads the elapsed time with Sleep(): to 5000 ms when the loading screen shows a story text
// (byte +276 of the screen object at this+980 - Alric's journal before the mines), otherwise to
// 1000 ms or 3000 ms. The two calls come right after each other, so before the town -> mines load
// the main thread slept a full 5 seconds with nothing drawn (0 frames, no I/O - measured with the
// TL_PROFILE sampling profiler). The journal still waits for "Continue" after the real load, so the
// text can be read as long as the player wants.
// This is the same function with the Sleep left out. TL_KEEP_LOAD_DELAYS=1 restores the original.

static bool KeepLoadDelays()
{
    static const bool keep = getenv("TL_KEEP_LOAD_DELAYS") != nullptr;
    return keep;
}

PPC_FUNC_IMPL(__imp__sub_82344EE0);
PPC_FUNC(sub_82344EE0)
{
    if (KeepLoadDelays())
    {
        __imp__sub_82344EE0(ctx, base);
        return;
    }

    const uint32_t self = ctx.r3.u32;
    const uint32_t begin = ctx.r4.u32;
    const uint32_t screen = PPC_LOAD_U32(self + 980);
    if (screen == 0)
        return;
    LOGFN("[perf] loading screen {} at {:.3f} s", (begin & 0xFF) ? "begin" : "end", double(Perf::NowNs()) / 1e9);

    uint32_t padMs = 0;
    if ((begin & 0xFF) != 0)
    {
        sub_821F8EE0(ctx, base);
        PPC_STORE_U32(self + 6332, ctx.r3.u32);
    }
    else
    {
        sub_821F8EE0(ctx, base);
        const uint32_t elapsed = ctx.r3.u32 - PPC_LOAD_U32(self + 6332);
        const bool storyText = PPC_LOAD_U8(PPC_LOAD_U32(self + 980) + 276) != 0;
        if (storyText)
            padMs = elapsed >= 5000 ? elapsed : 5000 - elapsed;
        else if (elapsed <= 1000)
            padMs = 1000 - elapsed;
        else if (elapsed <= 3000)
            padMs = 3000 - elapsed;
    }

    // screen->vtable[7](screen, begin)
    ctx.r3.u64 = PPC_LOAD_U32(self + 980);
    ctx.r4.u64 = begin;
    const uint32_t function = PPC_LOAD_U32(PPC_LOAD_U32(ctx.r3.u32) + 28);
    PPC_CALL_INDIRECT_FUNC(function);

    if (padMs != 0)
    {
        static std::atomic<uint32_t> s_logged;
        if (s_logged.fetch_add(1) < 20)
            LOGFN("[perf] loading screen: skipped the console's minimum-time Sleep({} ms)", padMs);
    }

    ctx.r3.u64 = self;
    sub_8233E7B8(ctx, base);

    const uint32_t flagHolder = PPC_LOAD_U32(0x835594CC);
    ctx.r3.u64 = PPC_LOAD_U32(0x835067D4);
    PPC_STORE_U8(flagHolder + 96, 1);
    sub_82426098(ctx, base);
    PPC_STORE_U8(PPC_LOAD_U32(0x835594CC) + 96, 0);
}

// ---------------------------------------------------------------------------------------------
// Step 11: sub_82860A50 is the guest CRT memcpy(dst, src, n) (returns dst in r3). A byte copy does
// not care about the guest's byte order, so the host's memmove does exactly the same, several times
// faster than the recompiled PowerPC loop (~3% of a zone load). memmove instead of memcpy keeps
// overlapping copies well defined. TL_GUEST_MEMCPY=1 uses the recompiled one.
PPC_FUNC_IMPL(__imp__sub_82860A50);
PPC_FUNC(sub_82860A50)
{
    static const bool guest = getenv("TL_GUEST_MEMCPY") != nullptr;
    if (guest)
    {
        __imp__sub_82860A50(ctx, base);
        return;
    }
    const uint32_t dst = ctx.r3.u32, src = ctx.r4.u32, n = ctx.r5.u32;
    if (n != 0)
        memmove(base + dst, base + src, n);
    // r3 = dst (unchanged)
}

// ---------------------------------------------------------------------------------------------
// sub_82777F10: D3DXCompileShader(pSrcData, SrcDataLen, pDefines, pInclude, pFunctionName, pProfile,
// Flags, ppShader, ppErrorMsgs, ppConstantTable, pExtra) - the Xbox 360 HLSL compiler, statically
// linked and running as recompiled PowerPC code. Ogre's RT Shader System generates the HLSL of every
// material at load time and compiles it here: after the other Step 9a fixes this was 20-28% of a zone
// load (about 0.6 s for the town, 0.6 s for the mines; ~170 compiles, none repeated in one session).
//
// Persistent cache: the compiled microcode (the ID3DXBuffer contents) is stored in
// <user>/shader_cache/hlsl/<key>.bin, key = hash of the source, macros, entry point, profile, flags and
// the extra parameter block. #include files come from the read-only game folder, so the source text
// identifies the program. On a hit the guest's own D3DXCreateBuffer (sub_82776D50) and
// D3DXGetShaderConstantTable (sub_82777F70, parses the constant table inside the microcode) build the
// same objects the compiler returns, without running the compiler. TL_NO_COMPILE_CACHE=1 disables it.

static std::filesystem::path CompileCacheDir()
{
    return Config::UserPath / "shader_cache" / "hlsl";
}

// Step 11: the cache directory is read into memory once by a background thread (started by the first
// compile call), so a lookup no longer opens a file on the game thread (a host file open costs ~0.5-1 ms
// with the virus scanner; a zone load does ~30-170 lookups). Until the thread is done the old
// per-file path is used.
static std::mutex g_hlslMutex;
static std::unordered_map<uint64_t, std::vector<uint8_t>> g_hlslBlobs;
static std::atomic<int> g_hlslState{ 0 }; // 0 not started, 1 loading, 2 in memory

static void StartHlslCachePreload()
{
    int expected = 0;
    if (!g_hlslState.compare_exchange_strong(expected, 1))
        return;
    std::thread([]
    {
        const uint64_t t0 = Perf::NowNs();
        std::unordered_map<uint64_t, std::vector<uint8_t>> blobs;
        std::error_code ec;
        for (auto& entry : std::filesystem::directory_iterator(CompileCacheDir(), ec))
        {
            const auto& p = entry.path();
            if (p.extension() != ".bin" || p.stem().string().size() != 16)
                continue;
            std::ifstream in(p, std::ios::binary);
            std::vector<uint8_t> blob((std::istreambuf_iterator<char>(in)), {});
            if (blob.size() >= 16)
                blobs.emplace(std::strtoull(p.stem().string().c_str(), nullptr, 16), std::move(blob));
        }
        size_t count;
        {
            std::lock_guard lock(g_hlslMutex);
            for (auto& [k, v] : blobs)
                g_hlslBlobs.try_emplace(k, std::move(v)); // entries stored meanwhile stay
            count = g_hlslBlobs.size();
        }
        g_hlslState = 2;
        LOGFN("[perf] HLSL compile cache: {} programs read into memory ({:.0f} ms)", count, double(Perf::NowNs() - t0) / 1e6);
    }).detach();
}

static uint64_t HashCompileInputs(uint8_t* base, const PPCContext& ctx, uint32_t extra)
{
    XXH3_state_t* state = XXH3_createState();
    XXH3_64bits_reset(state);
    const uint32_t src = ctx.r3.u32;
    uint32_t len = ctx.r4.u32;
    if (len == 0)
        len = uint32_t(strlen(reinterpret_cast<const char*>(base + src)));
    XXH3_64bits_update(state, base + src, len);
    auto addString = [&](uint32_t p)
    {
        const char* s = p ? reinterpret_cast<const char*>(base + p) : "";
        XXH3_64bits_update(state, s, strlen(s) + 1);
    };
    for (uint32_t d = ctx.r5.u32; d != 0; d += 8)
    {
        const uint32_t name = PPC_LOAD_U32(d), definition = PPC_LOAD_U32(d + 4);
        if (name == 0)
            break;
        addString(name);
        addString(definition);
    }
    addString(ctx.r7.u32);
    addString(ctx.r8.u32);
    const uint32_t flags = ctx.r9.u32;
    XXH3_64bits_update(state, &flags, sizeof(flags));
    if (extra)
        XXH3_64bits_update(state, base + extra, 48);
    const uint64_t h = XXH3_64bits_digest(state);
    XXH3_freeState(state);
    return h;
}

PPC_FUNC_IMPL(__imp__sub_82777F10);
PPC_FUNC(sub_82777F10)
{
    static const bool disabled = getenv("TL_NO_COMPILE_CACHE") != nullptr;
    static std::atomic<uint32_t> s_calls, s_hits, s_stored;

    const uint32_t ppShader = ctx.r10.u32;
    const uint32_t ppErrors = PPC_LOAD_U32(ctx.r1.u32 + 84);
    const uint32_t ppTable = PPC_LOAD_U32(ctx.r1.u32 + 92);
    const uint32_t extra = PPC_LOAD_U32(ctx.r1.u32 + 100);
    const bool cacheable = !disabled && ctx.r3.u32 != 0 && ppShader != 0;
    const uint64_t key = cacheable ? HashCompileInputs(base, ctx, extra) : 0;
    const auto path = CompileCacheDir() / fmt::format("{:016X}.bin", key);
    s_calls++;
    PPCRegister* const argRegs[8] = { &ctx.r3, &ctx.r4, &ctx.r5, &ctx.r6, &ctx.r7, &ctx.r8, &ctx.r9, &ctx.r10 };
    uint64_t args[8];
    for (int i = 0; i < 8; i++) args[i] = argRegs[i]->u64; // restored before a fallback compile

    if (cacheable)
        StartHlslCachePreload();
    if (cacheable)
    {
        std::vector<uint8_t> blob;
        if (g_hlslState.load() == 2)
        {
            std::lock_guard lock(g_hlslMutex);
            auto it = g_hlslBlobs.find(key);
            if (it != g_hlslBlobs.end())
                blob = it->second;
        }
        else
        {
            std::ifstream in(path, std::ios::binary);
            if (in)
                blob.assign(std::istreambuf_iterator<char>(in), {});
        }
        // must be a Xenos shader container (what D3DXGetShaderConstantTable accepts)
        const bool valid = blob.size() >= 16 && (((uint32_t(blob[0]) << 24) | (uint32_t(blob[1]) << 16) | (uint32_t(blob[2]) << 8)) == 0x102A1100);
        if (valid)
        {
            const uint64_t t0 = Perf::NowNs();
            const uint32_t savedR1 = ctx.r1.u32;
            ctx.r1.u64 = savedR1 - 128;          // our own guest frame: out-pointer slots at +96/+100
            const uint32_t slotBuffer = ctx.r1.u32 + 96, slotTable = ctx.r1.u32 + 100;
            PPC_STORE_U32(ctx.r1.u32, savedR1);  // back chain
            PPC_STORE_U32(slotBuffer, 0);
            PPC_STORE_U32(slotTable, 0);

            ctx.r3.u64 = uint32_t(blob.size());
            ctx.r4.u64 = slotBuffer;
            sub_82776D50(ctx, base);             // D3DXCreateBuffer(size, &buffer)
            int32_t hr = ctx.r3.s32;
            const uint32_t buffer = PPC_LOAD_U32(slotBuffer);
            const uint32_t data = buffer ? PPC_LOAD_U32(buffer + 12) : 0;
            if (hr >= 0 && data != 0 && PPC_LOAD_U32(buffer + 8) >= blob.size())
            {
                memcpy(base + data, blob.data(), blob.size());
                if (ppTable)
                {
                    ctx.r3.u64 = data;
                    ctx.r4.u64 = slotTable;
                    sub_82777F70(ctx, base);     // D3DXGetShaderConstantTable(pFunction, &table)
                    hr = ctx.r3.s32;
                }
            }
            else
                hr = -1;
            ctx.r1.u64 = savedR1;

            if (hr >= 0)
            {
                PPC_STORE_U32(ppShader, buffer);
                if (ppTable)
                    PPC_STORE_U32(ppTable, PPC_LOAD_U32(slotTable));
                if (ppErrors)
                    PPC_STORE_U32(ppErrors, 0);
                const uint32_t hits = ++s_hits;
                if (hits <= 2 || hits % 100 == 0)
                    LOGFN("[perf] HLSL compile cache: {} hits ({} calls)", hits, s_calls.load());
                Perf::Add(Perf::GuestCompile, Perf::NowNs() - t0);
                ctx.r3.u64 = 0; // S_OK
                return;
            }
            LOGFN_WARNING("[perf] HLSL compile cache entry {:016X} could not be used; compiling", key);
            for (int i = 0; i < 8; i++) argRegs[i]->u64 = args[i];
        }
    }

    // (cache miss: the original arguments are still in r3-r10 and on the stack)
    const uint64_t t0 = Perf::NowNs();
    __imp__sub_82777F10(ctx, base);
    Perf::Add(Perf::GuestCompile, Perf::NowNs() - t0);
    const int32_t hr = ctx.r3.s32;

    if (cacheable && hr >= 0)
    {
        const uint32_t buffer = PPC_LOAD_U32(ppShader);
        const uint32_t size = buffer ? PPC_LOAD_U32(buffer + 8) : 0;
        const uint32_t data = buffer ? PPC_LOAD_U32(buffer + 12) : 0;
        if (size >= 16 && size < 0x200000 && data && (PPC_LOAD_U32(data) & 0xFFFFFF00) == 0x102A1100)
        {
            std::error_code ec;
            std::filesystem::create_directories(CompileCacheDir(), ec);
            const auto tmp = path.string() + ".tmp";
            {
                std::ofstream out(tmp, std::ios::binary);
                out.write(reinterpret_cast<const char*>(base + data), size);
            }
            std::filesystem::rename(tmp, path, ec);
            {
                std::lock_guard lock(g_hlslMutex);
                g_hlslBlobs[key].assign(base + data, base + data + size);
            }
            const uint32_t stored = ++s_stored;
            if (stored <= 2 || stored % 100 == 0)
                LOGFN("[perf] HLSL compile cache: {} programs stored", stored);
        }
    }
}
