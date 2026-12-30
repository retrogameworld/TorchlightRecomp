// From UnleashedRecomp apu/driver/sdl2_driver.cpp (Sonic config enums replaced).
#include <stdafx.h>
#include <apu/audio.h>
#include <cpu/guest_thread.h>
#include <kernel/heap.h>
#include <os/logger.h>
#include <user/config.h>

static PPCFunc* g_clientCallback{};
static uint32_t g_clientCallbackParam{}; // pointer in guest memory
static SDL_AudioDeviceID g_audioDevice{};
static bool g_downMixToStereo;

static void CreateAudioDevice()
{
    if (g_audioDevice != NULL)
        SDL_CloseAudioDevice(g_audioDevice);

    bool surround = Config::Surround;
    int allowedChanges = surround ? SDL_AUDIO_ALLOW_CHANNELS_CHANGE : 0;

    SDL_AudioSpec desired{}, obtained{};
    desired.freq = XAUDIO_SAMPLES_HZ;
    desired.format = AUDIO_F32SYS;
    desired.channels = surround ? XAUDIO_NUM_CHANNELS : 2;
    desired.samples = XAUDIO_NUM_SAMPLES;
    g_audioDevice = SDL_OpenAudioDevice(nullptr, 0, &desired, &obtained, allowedChanges);

    if (obtained.channels != 2 && obtained.channels != XAUDIO_NUM_CHANNELS) // This check may fail only when surround sound is enabled.
    {
        SDL_CloseAudioDevice(g_audioDevice);
        g_audioDevice = SDL_OpenAudioDevice(nullptr, 0, &desired, &obtained, 0);
    }

    if (!g_audioDevice)
        LOGFN_ERROR("Failed to open audio device: {}", SDL_GetError());

    g_downMixToStereo = (obtained.channels == 2);
}

void XAudioInitializeSystem()
{
#ifdef _WIN32
    // Force wasapi on Windows.
    SDL_setenv("SDL_AUDIODRIVER", "wasapi", true);
#endif

    SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback");
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_APP_NAME, "Torchlight Recompiled");

    if (SDL_InitSubSystem(SDL_INIT_AUDIO) < 0)
    {
        LOGFN_ERROR("Failed to init audio subsystem: {}", SDL_GetError());
        return;
    }

    CreateAudioDevice();
}

static std::unique_ptr<std::thread> g_audioThread;
static volatile bool g_audioThreadShouldExit;

static void AudioThread()
{
    using namespace std::chrono_literals;

    GuestThreadContext ctx(0);

    size_t channels = g_downMixToStereo ? 2 : XAUDIO_NUM_CHANNELS;

    while (!g_audioThreadShouldExit)
    {
        uint32_t queuedAudioSize = SDL_GetQueuedAudioSize(g_audioDevice);
        constexpr size_t MAX_LATENCY = 10;
        const size_t callbackAudioSize = channels * XAUDIO_NUM_SAMPLES * sizeof(float);

        // Step 12c: log when the device ran dry (an audible gap / click) and slow game audio callbacks
        static uint32_t underruns = 0;
        static auto lastUnderrunLog = std::chrono::steady_clock::now();
        if (queuedAudioSize == 0 && g_clientCallback)
        {
            underruns++;
            const auto t = std::chrono::steady_clock::now();
            if (t - lastUnderrunLog > 1s)
            {
                LOGFN("[audio] output ran dry {} time(s) (gaps)", underruns);
                underruns = 0;
                lastUnderrunLog = t;
            }
        }
        // Step 12c: keep a few frames queued (about 21 ms). Before, one frame was made per wake-up, so the
        // queue sat at 0-1 frames and every late wake-up left the device without sound: ~30 tiny gaps
        // a second, heard as a repeating click (the author, most audible on quiet screens like Exit to Title).
        constexpr size_t TARGET_FRAMES = 4;
        for (size_t made = 0; made < MAX_LATENCY && (queuedAudioSize / callbackAudioSize) < TARGET_FRAMES; made++)
        {
            const auto t0 = std::chrono::steady_clock::now();
            ctx.ppcContext.r3.u32 = g_clientCallbackParam;
            g_clientCallback(ctx.ppcContext, g_memory.base);
            const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (ms > 20.0)
                LOGFN("[audio] game audio callback took {:.0f} ms", ms);
            const uint32_t after = SDL_GetQueuedAudioSize(g_audioDevice);
            if (after <= queuedAudioSize)
                break; // the game made no new frame
            queuedAudioSize = after;
        }

        auto now = std::chrono::steady_clock::now();
        constexpr auto INTERVAL = 1000000000ns * XAUDIO_NUM_SAMPLES / XAUDIO_SAMPLES_HZ;
        auto next = now + (INTERVAL - now.time_since_epoch() % INTERVAL);

        std::this_thread::sleep_for(std::chrono::floor<std::chrono::milliseconds>(next - now));

        while (std::chrono::steady_clock::now() < next)
            std::this_thread::yield();
    }
}

static void CreateAudioThread()
{
    SDL_PauseAudioDevice(g_audioDevice, 0);
    g_audioThreadShouldExit = false;
    g_audioThread = std::make_unique<std::thread>(AudioThread);
}

void XAudioRegisterClient(PPCFunc* callback, uint32_t param)
{
    auto* pClientParam = static_cast<uint32_t*>(g_userHeap.Alloc(sizeof(param)));
    ByteSwapInplace(param);
    *pClientParam = param;
    g_clientCallbackParam = g_memory.MapVirtual(pClientParam);
    g_clientCallback = callback;

    CreateAudioThread();
}

// Optional capture of the mixed output (stereo downmix, 16-bit 48 kHz WAV): audio_dump = "file.wav" in the
// config or --audio-dump <file.wav>. The header is rewritten about once a second so the file stays valid
// even if the process is killed. Also logs the peak level every ~5 seconds (quick "is it silent?" check).
static std::ofstream g_wavFile;
static uint32_t g_wavDataBytes = 0;
static bool g_wavTried = false;

static void WriteWavHeader()
{
    auto put32 = [](uint8_t* p, uint32_t v) { memcpy(p, &v, 4); };
    auto put16 = [](uint8_t* p, uint16_t v) { memcpy(p, &v, 2); };
    uint8_t h[44] = { 'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ' };
    put32(h + 4, 36 + g_wavDataBytes);
    put32(h + 16, 16); put16(h + 20, 1); put16(h + 22, 2); put32(h + 24, XAUDIO_SAMPLES_HZ);
    put32(h + 28, XAUDIO_SAMPLES_HZ * 4); put16(h + 32, 4); put16(h + 34, 16);
    memcpy(h + 36, "data", 4); put32(h + 40, g_wavDataBytes);
    auto pos = g_wavFile.tellp();
    g_wavFile.seekp(0);
    g_wavFile.write((const char*)h, 44);
    g_wavFile.seekp(pos);
    g_wavFile.flush();
}

static void CaptureFrame(be<float>* floatSamples)
{
    static uint64_t frames = 0;
    static float peak = 0.0f;
    static uint64_t nonSilentFrames = 0;
    float framePeak = 0.0f;

    int16_t pcm[2 * XAUDIO_NUM_SAMPLES];
    for (size_t i = 0; i < XAUDIO_NUM_SAMPLES; i++)
    {
        float c[6];
        for (size_t j = 0; j < 6; j++) c[j] = floatSamples[j * XAUDIO_NUM_SAMPLES + i];
        float l = c[0] + c[2] * 0.75f + c[4];
        float r = c[1] + c[2] * 0.75f + c[5];
        framePeak = std::max(framePeak, std::max(std::fabs(l), std::fabs(r)));
        pcm[i * 2 + 0] = int16_t(std::clamp(l, -1.0f, 1.0f) * 32767.0f);
        pcm[i * 2 + 1] = int16_t(std::clamp(r, -1.0f, 1.0f) * 32767.0f);
    }
    peak = std::max(peak, framePeak);
    if (framePeak > 0.001f) nonSilentFrames++;

    if (!Config::AudioDump.empty() && !g_wavTried)
    {
        g_wavTried = true;
        g_wavFile.open(std::filesystem::path(std::u8string_view((const char8_t*)Config::AudioDump.c_str())), std::ios::binary | std::ios::trunc);
        if (g_wavFile) { WriteWavHeader(); LOGFN("[audio] capturing mixed output to {}", Config::AudioDump); }
        else LOGFN_ERROR("[audio] cannot open {}", Config::AudioDump);
    }
    if (g_wavFile)
    {
        g_wavFile.write((const char*)pcm, sizeof(pcm));
        g_wavDataBytes += sizeof(pcm);
        if ((frames % 188) == 0) WriteWavHeader(); // ~1 s
    }

    if ((++frames % 940) == 0) // ~5 s at 187.5 frames/s
    {
        LOGFN("[audio] {:.0f} s: peak {:.3f}, non-silent frames {} of 940", frames * double(XAUDIO_NUM_SAMPLES) / XAUDIO_SAMPLES_HZ, peak, nonSilentFrames);
        peak = 0.0f;
        nonSilentFrames = 0;
    }
}

void XAudioSubmitFrame(void* samples)
{
    auto floatSamples = reinterpret_cast<be<float>*>(samples);
    CaptureFrame(floatSamples);

    if (g_downMixToStereo)
    {
        // 0: left 1.0f, right 0.0f
        // 1: left 0.0f, right 1.0f
        // 2: left 0.75f, right 0.75f
        // 3: left 0.0f, right 0.0f
        // 4: left 1.0f, right 0.0f
        // 5: left 0.0f, right 1.0f

        std::array<float, 2 * XAUDIO_NUM_SAMPLES> audioFrames;

        for (size_t i = 0; i < XAUDIO_NUM_SAMPLES; i++)
        {
            float ch0 = floatSamples[0 * XAUDIO_NUM_SAMPLES + i];
            float ch1 = floatSamples[1 * XAUDIO_NUM_SAMPLES + i];
            float ch2 = floatSamples[2 * XAUDIO_NUM_SAMPLES + i];
            float ch3 = floatSamples[3 * XAUDIO_NUM_SAMPLES + i];
            float ch4 = floatSamples[4 * XAUDIO_NUM_SAMPLES + i];
            float ch5 = floatSamples[5 * XAUDIO_NUM_SAMPLES + i];

            audioFrames[i * 2 + 0] = (ch0 + ch2 * 0.75f + ch4) * Config::MasterVolume;
            audioFrames[i * 2 + 1] = (ch1 + ch2 * 0.75f + ch5) * Config::MasterVolume;
        }

        SDL_QueueAudio(g_audioDevice, &audioFrames, sizeof(audioFrames));
    }
    else
    {
        std::array<float, XAUDIO_NUM_CHANNELS * XAUDIO_NUM_SAMPLES> audioFrames;

        for (size_t i = 0; i < XAUDIO_NUM_SAMPLES; i++)
        {
            for (size_t j = 0; j < XAUDIO_NUM_CHANNELS; j++)
                audioFrames[i * XAUDIO_NUM_CHANNELS + j] = floatSamples[j * XAUDIO_NUM_SAMPLES + i] * Config::MasterVolume;
        }

        SDL_QueueAudio(g_audioDevice, &audioFrames, sizeof(audioFrames));
    }
}
