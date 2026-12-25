#include "vsport/win32_audio.hpp"
#include "vsport/audio_resampler.hpp"

#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#endif

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

namespace vsport {

#ifdef _WIN32
namespace {

// Queue depth the WASAPI path aims for, in milliseconds. It starts low and grows by one step
// after an underrun (a host frame that came late), up to the old WinMM pool size, and shrinks by
// one step again after a while without one: a one-off hitch (window dragged, state loaded,
// another program busy) no longer keeps the extra latency for the rest of the session.
constexpr u32 WASAPI_TARGET_MIN_MS  = 40;
constexpr u32 WASAPI_TARGET_STEP_MS = 10;
constexpr u32 WASAPI_TARGET_MAX_MS  = 120;
constexpr ULONGLONG WASAPI_SHRINK_AFTER_MS = 10000;

template <typename T> void release(T*& p) {
    if (p != nullptr) { p->Release(); p = nullptr; }
}

} // namespace

struct Win32AudioOut::Impl {
    // WinMM fallback (used only when WASAPI cannot be opened)
    static constexpr std::size_t NUM_BUFFERS       = 8;
    static constexpr std::size_t FRAMES_PER_BUFFER = 735; // 44100 / 60 = 735 stereo frames (~16.6 ms)

    HWAVEOUT hwave = nullptr;
    std::array<WAVEHDR, NUM_BUFFERS> headers{};
    std::array<std::vector<s16>, NUM_BUFFERS> pcm_storage{};

    // WASAPI shared mode
    IAudioClient* client       = nullptr;
    IAudioRenderClient* render = nullptr;
    u32 buffer_frames  = 0;
    u32 target_ms      = WASAPI_TARGET_MIN_MS;
    u32 device_rate    = 44100; // The sound card's own rate: the SPU's sound is resampled to it
    StereoResampler resampler;
    QueueRateControl rate;
    std::vector<s16> out;
    bool started       = false;
    bool primed        = false; // Something was written since the start, so an empty queue is an underrun
    bool com_owned     = false;
    u32 sample_rate    = 44100;
    DWORD retry_tick   = 0;     // Device lost (unplugged headphones): when to try reopening
    ULONGLONG calm_since = 0;   // Last underrun or shrink step
    u64 dropped_frames = 0;     // Sound thrown away to keep the delay down (heard as a skip)
    u32 underruns      = 0;     // Times the queue ran dry (heard as a gap)

    std::vector<s16> staging;

    bool open_wasapi() {
        IMMDeviceEnumerator* en = nullptr;
        IMMDevice* dev          = nullptr;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                      __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&en));
        if (SUCCEEDED(hr)) hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
        if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client));
        release(dev);
        release(en);
        if (FAILED(hr)) { release(client); return false; }

        // 16-bit stereo at the rate the sound card mixes at (usually 48 kHz): the resampling to it
        // is ours (StereoResampler), Windows only converts the sample format and channels
        device_rate = sample_rate;
        WAVEFORMATEX* mix = nullptr;
        if (SUCCEEDED(client->GetMixFormat(&mix)) && mix != nullptr) {
            if (mix->nSamplesPerSec >= 22050 && mix->nSamplesPerSec <= 384000) device_rate = mix->nSamplesPerSec;
            CoTaskMemFree(mix);
        }
        WAVEFORMATEX wfx{};
        wfx.wFormatTag      = WAVE_FORMAT_PCM;
        wfx.nChannels       = 2;
        wfx.nSamplesPerSec  = device_rate;
        wfx.wBitsPerSample  = 16;
        wfx.nBlockAlign     = 4;
        wfx.nAvgBytesPerSec = device_rate * 4u;
        const DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        const REFERENCE_TIME buffer_100ns = 2000000; // 200 ms room; the queue is kept far below that
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, buffer_100ns, 0, &wfx, nullptr);
        if (SUCCEEDED(hr)) hr = client->GetBufferSize(&buffer_frames);
        if (SUCCEEDED(hr)) hr = client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&render));
        if (FAILED(hr)) { close_wasapi(); return false; }
        target_ms = WASAPI_TARGET_MIN_MS;
        started = primed = false;
        resampler.reset();
        return true;
    }

    void close_wasapi() {
        if (client != nullptr && started) client->Stop();
        release(render);
        release(client);
        started = primed = false;
    }

    bool open_winmm() {
        WAVEFORMATEX wfx{};
        wfx.wFormatTag      = WAVE_FORMAT_PCM;
        wfx.nChannels       = 2;
        wfx.nSamplesPerSec  = sample_rate;
        wfx.wBitsPerSample  = 16;
        wfx.nBlockAlign     = 4;
        wfx.nAvgBytesPerSec = sample_rate * 4u;
        if (waveOutOpen(&hwave, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
            hwave = nullptr;
            return false;
        }
        for (std::size_t i = 0; i < NUM_BUFFERS; ++i) {
            pcm_storage[i].assign(FRAMES_PER_BUFFER * 2u, 0);
            auto& hdr          = headers[i];
            hdr                = WAVEHDR{};
            hdr.lpData         = reinterpret_cast<LPSTR>(pcm_storage[i].data());
            hdr.dwBufferLength = static_cast<DWORD>(FRAMES_PER_BUFFER * 2u * sizeof(s16));
            waveOutPrepareHeader(hwave, &hdr, sizeof(WAVEHDR));
            hdr.dwFlags |= WHDR_DONE;
        }
        return true;
    }

    void close_winmm() {
        if (hwave == nullptr) return;
        waveOutReset(hwave);
        for (std::size_t i = 0; i < NUM_BUFFERS; ++i) {
            if ((headers[i].dwFlags & WHDR_PREPARED) != 0) waveOutUnprepareHeader(hwave, &headers[i], sizeof(WAVEHDR));
        }
        waveOutClose(hwave);
        hwave = nullptr;
    }
};

// Copies n frames from staging to dst with mute and volume applied
static void mix_out(s16* dst, const s16* src, std::size_t frames, bool muted, u32 volume) {
    const std::size_t n = frames * 2u;
    if (muted) {
        std::fill(dst, dst + n, static_cast<s16>(0));
    } else if (volume >= 100u) {
        std::memcpy(dst, src, n * sizeof(s16));
    } else {
        for (std::size_t s = 0; s < n; ++s) {
            dst[s] = static_cast<s16>((static_cast<s32>(src[s]) * static_cast<s32>(volume)) / 100);
        }
    }
}
#else
struct Win32AudioOut::Impl {};
#endif

Win32AudioOut::Win32AudioOut() : impl_(new Impl()) {}

Win32AudioOut::~Win32AudioOut() {
    shutdown();
    delete impl_;
}

bool Win32AudioOut::initialize(u32 sample_rate) {
    shutdown();
#ifdef _WIN32
    impl_->sample_rate = sample_rate;
    // WASAPI needs COM on this thread; RPC_E_CHANGED_MODE means it is already up in another mode
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    impl_->com_owned  = SUCCEEDED(com);
    if (impl_->open_wasapi()) {
        backend_ = "WASAPI";
    } else if (impl_->open_winmm()) {
        backend_ = "WinMM";
    } else {
        backend_ = nullptr;
        return false;
    }
    open_ = true;
    return true;
#else
    (void)sample_rate;
    return false;
#endif
}

void Win32AudioOut::shutdown() {
#ifdef _WIN32
    impl_->close_wasapi();
    impl_->close_winmm();
    if (impl_->com_owned) {
        CoUninitialize();
        impl_->com_owned = false;
    }
#endif
    open_    = false;
    backend_ = nullptr;
}

std::string Win32AudioOut::stats() const {
#ifdef _WIN32
    char s[128];
    std::snprintf(s, sizeof s, "%u Hz, %llu frames dropped, %u times ran dry, speed %.4f..%.4f", impl_->device_rate,
                  static_cast<unsigned long long>(impl_->dropped_frames), impl_->underruns, impl_->rate.lowest(), impl_->rate.highest());
    return s;
#else
    return {};
#endif
}

u32 Win32AudioOut::queue_ms() const noexcept {
#ifdef _WIN32
    if (impl_->client != nullptr) return impl_->target_ms;
    if (impl_->hwave != nullptr) return static_cast<u32>(Impl::NUM_BUFFERS * Impl::FRAMES_PER_BUFFER * 1000u / impl_->sample_rate);
#endif
    return 0;
}

void Win32AudioOut::pump_from_spu(PsxSpu& spu) {
#ifdef _WIN32
    Impl& m = *impl_;
    // Device lost earlier: try to reopen once a second, meanwhile keep the SPU queue trimmed
    if (open_ && m.client == nullptr && m.hwave == nullptr && GetTickCount() - m.retry_tick >= 1000u) {
        m.retry_tick = GetTickCount();
        if (m.open_wasapi()) backend_ = "WASAPI";
    }

    if (m.client != nullptr) {
        UINT32 padding = 0;
        HRESULT hr     = m.client->GetCurrentPadding(&padding);
        if (SUCCEEDED(hr)) {
            const ULONGLONG now = GetTickCount64();
            if (m.calm_since == 0) m.calm_since = now;
            if (m.started && m.primed && padding == 0) {
                if (m.target_ms < WASAPI_TARGET_MAX_MS) m.target_ms += WASAPI_TARGET_STEP_MS; // Ran dry: allow a little more queue
                ++m.underruns;
                m.calm_since = now;
            } else if (m.target_ms > WASAPI_TARGET_MIN_MS && now - m.calm_since >= WASAPI_SHRINK_AFTER_MS) {
                m.target_ms -= WASAPI_TARGET_STEP_MS; // Steady for a while: give the latency back
                m.calm_since = now;
            }
            // Everything the SPU made goes into the resampler; what waits there and in the sound
            // card is the delay, which the speed keeps at the target (in SPU frames)
            if (const std::size_t n = spu.buffered_frames(); n > 0) {
                const std::size_t got = spu.pop_samples(m.staging, n);
                m.resampler.push(m.staging.data(), got);
            }
            const double ratio  = static_cast<double>(PsxSpu::SAMPLE_RATE) / static_cast<double>(m.device_rate);
            const u32 target    = std::min(m.target_ms * m.device_rate / 1000u, m.buffer_frames); // Device frames
            // The queue holds the target plus one game frame: a frame's sound arrives at once
            const double target_in = static_cast<double>(target) * ratio + PsxSpu::SAMPLE_RATE / 50.0;
            const double level_in  = m.resampler.buffered() + static_cast<double>(padding) * ratio;
            // Far too much (fast forward, a long pause): the oldest sound goes, as before
            if (level_in > target_in * 2.0 + PsxSpu::SAMPLE_RATE / 10.0) {
                m.dropped_frames += m.resampler.drop_to(static_cast<std::size_t>(target_in));
            }
            const double speed = m.started ? m.rate.update(level_in, target_in) : 1.0;
            // Not started yet: wait until the queue can be filled to the target once
            const bool ready = m.started || m.resampler.buffered() >= static_cast<double>(target) * ratio;
            const u32 want   = (ready && padding < target) ? target - padding : 0u;
            if (want > 0) {
                m.out.resize(static_cast<std::size_t>(want) * 2u);
                const std::size_t got = m.resampler.pull(m.out.data(), want, ratio * speed);
                if (got > 0) {
                    BYTE* dst = nullptr;
                    hr        = m.render->GetBuffer(static_cast<UINT32>(got), &dst);
                    if (SUCCEEDED(hr)) {
                        mix_out(reinterpret_cast<s16*>(dst), m.out.data(), got, muted_, volume_percent_);
                        hr = m.render->ReleaseBuffer(static_cast<UINT32>(got), 0);
                        m.primed = true;
                    }
                }
            }
            if (SUCCEEDED(hr) && !m.started && m.primed) {
                hr = m.client->Start();
                m.started = SUCCEEDED(hr);
            }
        }
        if (FAILED(hr)) { // AUDCLNT_E_DEVICE_INVALIDATED and the like: reopen later
            m.close_wasapi();
            m.retry_tick = GetTickCount();
        }
        return;
    }
    if (m.hwave == nullptr) {
        // Keep SPU queue trimmed even if no speaker device is open
        if (spu.buffered_frames() > PsxSpu::SAMPLE_RATE) {
            spu.pop_samples(m.staging, spu.buffered_frames() - (PsxSpu::SAMPLE_RATE / 2u));
        }
        return;
    }

    for (std::size_t i = 0; i < Impl::NUM_BUFFERS; ++i) {
        auto& hdr = m.headers[i];
        if ((hdr.dwFlags & WHDR_DONE) == 0) continue;
        if (spu.buffered_frames() < Impl::FRAMES_PER_BUFFER) break;

        const std::size_t got = spu.pop_samples(m.staging, Impl::FRAMES_PER_BUFFER);
        if (got == 0) break;
        mix_out(m.pcm_storage[i].data(), m.staging.data(), got, muted_, volume_percent_);
        if (got < Impl::FRAMES_PER_BUFFER) {
            std::fill(m.pcm_storage[i].begin() + static_cast<std::ptrdiff_t>(got * 2u), m.pcm_storage[i].end(), s16{0});
        }
        hdr.dwBufferLength = static_cast<DWORD>(Impl::FRAMES_PER_BUFFER * 2u * sizeof(s16));
        waveOutWrite(m.hwave, &hdr, sizeof(WAVEHDR));
    }

    // Prevent audio drift accumulation if host ran faster than 60fps
    if (spu.buffered_frames() > Impl::FRAMES_PER_BUFFER * Impl::NUM_BUFFERS) {
        const std::size_t excess = spu.buffered_frames() - (Impl::FRAMES_PER_BUFFER * 4u);
        spu.pop_samples(m.staging, excess);
    }
#else
    (void)spu;
#endif
}

} // namespace vsport
