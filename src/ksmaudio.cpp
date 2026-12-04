#include "ksmaudio/Diagnostics.hpp"
#include "ksmaudio/ksmaudio.hpp"
#include "AsioOutput.hpp"
#include "bass.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include <array>
#include <unordered_map>
#include <mutex>
#include <chrono>
#include <stdexcept>
#include "OutputResources.hpp"
#ifdef _WIN32
#include <windows.h>
#include "../ThirdParty_Windows/bassasio/bassasio.h"
#include "../ThirdParty_Windows/bassmix/bassmix.h"
#endif

#include "ksmaudio/MasterLimiter.hpp"
#include "ksmaudio/DenormalGuard.hpp"
#include "LazerTiming.hpp" // KSM_LAZER_TIMING / _BUFFER / _SE_LEAD_MS / KSM_LAZER_FAST_SE (non-ASIO output only)

// KSM_MASTER_LIMITER (default true): the master limiter on the ASIO mixer and on the device mix (MasterLimiter.hpp).
// false: no limiter. Read only in this file.
#ifndef KSM_MASTER_LIMITER
#define KSM_MASTER_LIMITER true
#endif

namespace ksmaudio
{
    namespace
    {
        // Scoped to the synchronous transition thread. The real-time callback has no observer.
        thread_local const std::function<void(const char*)>* s_initTrace = nullptr;
        class InitTraceScope
        {
            const std::function<void(const char*)>* m_previousTraceObserver;

        public:
            explicit InitTraceScope(const std::function<void(const char*)>& observer)
                : m_previousTraceObserver(s_initTrace)
            {
                s_initTrace = observer ? &observer : nullptr;
            }
            ~InitTraceScope()
            {
                s_initTrace = m_previousTraceObserver;
            }
        };
        void ReportInit(const std::string& message) noexcept
        {
            if (s_initTrace)
            {
                try
                {
                    (*s_initTrace)(message.c_str());
                }
                catch (...)
                {
                }
            }
        }
        template <class F>
        auto TraceInitCall(const char* name, F&& operation)
        {
            if (!s_initTrace)
                return operation();
            ReportInit(std::string("BEGIN ") + name);
            const auto start = std::chrono::steady_clock::now();
            const auto result = operation();
            const int error = BASS_ErrorGetCode();
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
            ReportInit(std::string("END ") + name + " result=" + std::to_string(static_cast<std::uint64_t>(result)) +
                       " bass_error=" + std::to_string(error) + " elapsed_ms=" + std::to_string(elapsed / 1000.0));
            return result;
        }
        double s_masterVolume = 1.0;
        bool s_isMuted = false;
        AudioOutputStatus s_status;
        double s_transitionGain = 1.0;
        bool s_available = false, s_reportedValid = false;
        std::uint64_t s_generation = 0, s_outputFrame = 0, s_scheduledEvents = 0, s_lateEvents = 0, s_rejectedEvents = 0;
        std::recursive_mutex s_outputMutex;
        struct ScheduledSample
        {
            const Sample* owner = nullptr;
            std::uint64_t frame = 0;
            double volume = 1;
        };
        std::array<ScheduledSample, 4096> s_events{};
        struct TransportOrigin
        {
            QWORD position = 0;
            std::uint64_t frame = 0;
            QWORD pausedPosition = 0;
            bool paused = true;
        };
        std::unordered_map<DWORD, TransportOrigin> s_origins;

        std::atomic<float> s_gain{1.0f};
        MasterLimiter s_limiter;
        HSTREAM s_deviceMix = 0;
        double s_limiterDelaySec = 0;   // 0 unless the DSP is really attached
        bool s_limiterAttached = false;
        bool s_fastAttached = false;
        void CALLBACK FastSamplesDSP(HDSP, DWORD, void* buffer, DWORD length, void* user)
        {
            const detail::DenormalGuard denormalGuard;
            const auto now = std::chrono::steady_clock::now();
            auto* mixer = static_cast<detail::FastSampleMixer*>(user);
            const DWORD frames = length / (sizeof(float) * static_cast<DWORD>(mixer->channels()));
            mixer->render(static_cast<float*>(buffer), frames,
                          std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
        }
        void CALLBACK MasterLimiterDSP(HDSP, DWORD, void* buffer, DWORD length, void* user) {
            const detail::DenormalGuard denormalGuard;
            auto* lim = static_cast<MasterLimiter*>(user);
            auto* buf = static_cast<float*>(buffer);
            const DWORD n = length / sizeof(float);
            lim->process(buf, n / lim->channels());
            if (!IsASIOActive()) {
                const float g = s_gain.load(std::memory_order_relaxed);
                for (DWORD i = 0; i < n; ++i) buf[i] *= g;
            }
        }

        /* constexpr BASS_BFX_COMPRESSOR2 kBusCompressorParams{
            .fGain      = 0.0f,    // no makeup; set so normal passages sound about as loud as with it bypassed
            .fThreshold = 0.0f,    // only overs above 0 dBFS are compressed
            .fRatio     = 4.0f,    // 2–4 is the usual punch range
            .fAttack    = 20.0f,   // ms; 10–30 lets the transient through; lower = less punch
            .fRelease   = 80.0f,   // ms; should recover before the next note
            .lChannel   = BASS_BFX_CHANALL,
        }; */

#ifdef _WIN32
        struct AddonAPI
        {
            HMODULE asio = nullptr, mix = nullptr;
#define ASIO_API(name) decltype(&BASS_ASIO_##name) asio##name = nullptr
            ASIO_API(GetVersion);
            ASIO_API(SetUnicode);
            ASIO_API(SetWindow);
            ASIO_API(GetDeviceInfo);
            ASIO_API(Init);
            ASIO_API(Free);
            ASIO_API(GetInfo);
            ASIO_API(SetRate);
            ASIO_API(GetRate);
            ASIO_API(Start);
            ASIO_API(Stop);
            ASIO_API(IsStarted);
            ASIO_API(GetLatency);
            ASIO_API(ErrorGetCode);
            ASIO_API(SetNotify);
            ASIO_API(ChannelEnable);
            ASIO_API(ChannelJoin);
            ASIO_API(ChannelSetFormat);
            ASIO_API(ChannelSetRate);
#undef ASIO_API
#define MIX_API(name) decltype(&BASS_Mixer_##name) mix##name = nullptr
            MIX_API(GetVersion);
            MIX_API(StreamCreate);
            MIX_API(StreamAddChannel);
            MIX_API(ChannelGetMixer);
            MIX_API(ChannelFlags);
            MIX_API(ChannelGetPositionEx);
            MIX_API(ChannelSetPosition);
            MIX_API(ChannelIsActive);
            MIX_API(ChannelGetData);
#undef MIX_API
        } s_api;
        HSTREAM s_mixer = 0;
        bool s_asioInitialized = false;
        std::atomic<unsigned int> s_reset{ 0 };
        std::atomic<ULONGLONG> s_lastCallback{ 0 };
        std::atomic<DWORD> s_callbackFrames{ 0 };
        std::atomic<bool> s_callbackError{ false };
        std::atomic<LONGLONG> s_callbackQpc{ 0 };

        HMODULE LoadLocalAddon(const wchar_t* name)
        {
            wchar_t path[32768]{};
            const DWORD size = GetModuleFileNameW(nullptr, path, 32768);
            if (!size || size >= 32768)
                return nullptr;
            std::wstring full(path, size);
            full.resize(full.find_last_of(L"\\/") + 1);
            full += name;
            return LoadLibraryExW(full.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        template <class T>
        bool Bind(HMODULE module, T& target, const char* name)
        {
            target = reinterpret_cast<T>(GetProcAddress(module, name));
            return target != nullptr;
        }
        bool LoadASIO()
        {
            if (s_api.asio)
                return true;
            s_api.asio = LoadLocalAddon(L"bassasio.dll");
            if (!s_api.asio)
                return false;
            bool ok = true;
#define BIND(name) ok = Bind(s_api.asio, s_api.asio##name, "BASS_ASIO_" #name) && ok
            BIND(GetVersion);
            BIND(SetUnicode);
            BIND(SetWindow);
            BIND(GetDeviceInfo);
            BIND(Init);
            BIND(Free);
            BIND(GetInfo);
            BIND(SetRate);
            BIND(GetRate);
            BIND(Start);
            BIND(Stop);
            BIND(IsStarted);
            BIND(GetLatency);
            BIND(ErrorGetCode);
            BIND(SetNotify);
            BIND(ChannelEnable);
            BIND(ChannelJoin);
            BIND(ChannelSetFormat);
            BIND(ChannelSetRate);
#undef BIND
            if (!ok || HIWORD(s_api.asioGetVersion()) != BASSASIOVERSION)
            {
                FreeLibrary(s_api.asio);
                s_api.asio = nullptr;
                return false;
            }
            s_api.asioSetUnicode(TRUE);
            return true;
        }
        bool LoadMixer()
        {
            if (s_api.mix)
                return true;
            s_api.mix = LoadLocalAddon(L"bassmix.dll");
            if (!s_api.mix)
                return false;
            bool ok = true;
#define BIND(name) ok = Bind(s_api.mix, s_api.mix##name, "BASS_Mixer_" #name) && ok
            BIND(GetVersion);
            BIND(StreamCreate);
            BIND(StreamAddChannel);
            BIND(ChannelGetMixer);
            BIND(ChannelFlags);
            BIND(ChannelGetPositionEx);
            BIND(ChannelSetPosition);
            BIND(ChannelIsActive);
            BIND(ChannelGetData);
#undef BIND
            if (!ok || HIWORD(s_api.mixGetVersion()) != BASSVERSION)
            {
                FreeLibrary(s_api.mix);
                s_api.mix = nullptr;
                return false;
            }
            return true;
        }
        std::string UTF8(const wchar_t* text)
        {
            if (!text)
                return {};
            const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
            if (size <= 1)
                return {};
            std::string value(size, '\0');
            WideCharToMultiByte(CP_UTF8, 0, text, -1, value.data(), size, nullptr, nullptr);
            value.pop_back();
            return value;
        }
        DWORD CALLBACK RenderASIO(BOOL, DWORD, void* buffer, DWORD length, void*)
        {
            // The ASIO driver requests interleaved float stereo. No UI or file I/O here.
            qa::Role("ASIO");
            qa::Scope qaCallback{ "ASIO.callback" };
            if (qa::enabled)
            {
                ++qa::callbacks;
                qa::audioFrames.fetch_add(length / (2 * sizeof(float)));
            }
            // The block starts playing one block after this buffer switch, so the clock's reference
            // time is the start of the callback, not its end (rendering takes time).
            LARGE_INTEGER switchTime;
            QueryPerformanceCounter(&switchTime);
            qa::Phase("ASIO.wait_output_mutex");
            s_lastCallback.store(GetTickCount64(), std::memory_order_relaxed);
            s_callbackFrames.store(length / (2 * sizeof(float)), std::memory_order_relaxed);
            std::lock_guard guard(s_outputMutex);
            qa::Phase("ASIO.render");
            const std::uint64_t endFrame = s_outputFrame + length / (2 * sizeof(float));
            DWORD offset = 0;
            while (s_outputFrame < endFrame)
            {
                std::uint64_t next = endFrame;
                for (auto& event : s_events)
                {
                    if (!event.owner)
                        continue;
                    if (event.frame <= s_outputFrame)
                    {
                        const auto fire = event;
                        event.owner = nullptr;
                        fire.owner->play(fire.volume);
                    }
                    else
                        next = (std::min)(next, event.frame);
                }
                const DWORD bytes = static_cast<DWORD>(next - s_outputFrame) * 2 * sizeof(float);
                auto* target = static_cast<char*>(buffer) + offset;
                qa::Scope render{ "ASIO.BASS_ChannelGetData" };
                DWORD received = BASS_ChannelGetData(s_mixer, target, bytes);
                if (received == static_cast<DWORD>(-1))
                {
                    s_callbackError = true;
                    received = 0;
                }
                if (received < bytes)
                    std::memset(target + received, 0, bytes - received);
                offset += bytes;
                s_outputFrame = next;
            }
            const float gain = s_gain.load(std::memory_order_relaxed);
            auto* samples = static_cast<float*>(buffer);
            for (DWORD i = 0; i < length / sizeof(float); ++i)
                samples[i] *= gain;
            s_callbackQpc.store(switchTime.QuadPart, std::memory_order_release); // under the output mutex, paired with s_outputFrame
            return length;
        }
        void CALLBACK NotifyASIO(DWORD notification, void*)
        {
            qa::Event("ASIO_NOTIFY", notification);
            s_reset.store(notification, std::memory_order_relaxed);
        }
        void CloseASIO()
        {
            if (s_asioInitialized)
            {
                if (s_api.asioIsStarted())
                    qa::Call("BASS_ASIO_Stop", 0, [&]
                             {
                                 return s_api.asioStop();
                             },
                             [&]
                             {
                                 return s_api.asioErrorGetCode();
                             });
                s_api.asioSetNotify(nullptr, nullptr);
                qa::Call("BASS_ASIO_Free", 0, [&]
                         {
                             return s_api.asioFree();
                         },
                         [&]
                         {
                             return s_api.asioErrorGetCode();
                         });
                s_asioInitialized = false;
            }
            if (s_mixer)
            {
                BASS_StreamFree(s_mixer);
                s_mixer = 0;
            }
            s_reset = 0;
            s_callbackError = false;
            s_callbackQpc = 0;
        }
        std::string ASIOError(const char* operation)
        {
            return std::string(operation) + " (ASIO error " + std::to_string(s_api.asioErrorGetCode()) + ")";
        }
        bool InitASIO(void* window, const std::string& requestedDriver)
        {
            if (!LoadASIO() || !LoadMixer())
            {
                s_status.warning = "Cannot load compatible x64 bassasio.dll / bassmix.dll next to the executable.";
                return false;
            }
            int selected = -1;
            BASS_ASIO_DEVICEINFO device{};
            for (DWORD i = 0; s_api.asioGetDeviceInfo(i, &device); ++i)
            {
                const auto name = UTF8(reinterpret_cast<const wchar_t*>(device.name));
                if (requestedDriver.empty() || requestedDriver == name)
                {
                    selected = static_cast<int>(i);
                    s_status.driver = name;
                    break;
                }
            }
            if (selected < 0)
            {
                s_status.warning = requestedDriver.empty() ? "No ASIO driver is installed." : "Selected ASIO driver is unavailable: " + requestedDriver;
                return false;
            }
            s_api.asioSetWindow(static_cast<HWND>(window));
            if (!s_api.asioInit(selected, BASS_ASIO_THREAD))
            {
                s_status.warning = ASIOError("Cannot open ") + ": " + s_status.driver;
                return false;
            }
            s_asioInitialized = true;
            BASS_ASIO_INFO info{};
            if (!s_api.asioGetInfo(&info) || info.outputs < 2)
            {
                s_status.warning = "ASIO device must expose at least two output channels.";
                return false;
            }
            // Avoid resetting an already usable shared hardware clock. In particular,
            // some drivers reject SetRate while another client owns the same clock.
            const double currentRate = s_api.asioGetRate();
            const auto supportedRate = [](double value)
            {
                return std::isfinite(value) && (value == 44100.0 || value == 48000.0);
            };
            qa::Event("ASIO_RATE_CURRENT", std::isfinite(currentRate) && currentRate > 0 && currentRate < 1000000 ? static_cast<std::uint64_t>(currentRate) : 0, supportedRate(currentRate) ? 1 : 0);
            if (!supportedRate(currentRate))
            {
                if (!s_api.asioSetRate(44100.0) && !s_api.asioSetRate(48000.0))
                {
                    s_status.warning = ASIOError("Cannot select 44100/48000 Hz (unsupported or clock owned by another client)");
                    return false;
                }
            }
            const double rate = s_api.asioGetRate();
            if (!supportedRate(rate))
            {
                s_status.warning = "ASIO sample rate readback is invalid or outside tested 44100/48000 Hz.";
                return false;
            }
            qa::Event(supportedRate(currentRate) ? "ASIO_RATE_PRESERVED" : "ASIO_RATE_SELECTED",
                      static_cast<std::uint64_t>(rate));
            // NULL BASS device: decoding only, no duplicate Windows playback.
            if (!BASS_Init(0, static_cast<DWORD>(rate), 0, static_cast<HWND>(window), nullptr))
            {
                s_status.warning = "Cannot initialize BASS decoding device: " + std::to_string(BASS_ErrorGetCode());
                return false;
            }
            BASS_SetConfig(BASS_CONFIG_FLOATDSP, TRUE);
            BASS_SetConfig(BASS_CONFIG_MIXER_POSEX, 2000);
            if (!BASS_FX_GetVersion())
            {
                s_status.warning = "Cannot load BASS_FX.";
                return false;
            }
            s_mixer = s_api.mixStreamCreate(static_cast<DWORD>(rate), 2,
                                            BASS_SAMPLE_FLOAT | BASS_STREAM_DECODE | BASS_MIXER_NONSTOP | BASS_MIXER_POSEX);
            if (!s_mixer)
            {
                s_status.warning = "Cannot create ASIO mixer: " + std::to_string(BASS_ErrorGetCode());
                return false;
            }
            if (!s_api.asioChannelEnable(FALSE, 0, RenderASIO, nullptr) || !s_api.asioChannelJoin(FALSE, 1, 0) || !s_api.asioChannelSetFormat(FALSE, 0, BASS_ASIO_FORMAT_FLOAT) || !s_api.asioChannelSetRate(FALSE, 0, rate) || !s_api.asioSetNotify(NotifyASIO, nullptr))
            {
                s_status.warning = ASIOError("Cannot configure ASIO stereo output");
                return false;
            }
            s_reset = 0;
            s_callbackError = false;
            s_lastCallback = GetTickCount64();
            s_callbackFrames = 0;
            // Defaults live in MasterLimiter::Params. A/B examples: { .softSlope = 1.0 } (shaper off), { .truePeak = false }
            s_limiter.reset(rate, 2, MasterLimiter::Params{});
            const bool limiterAttached = KSM_MASTER_LIMITER && BASS_ChannelSetDSP(s_mixer, MasterLimiterDSP, &s_limiter, 0) != 0;
            // BASS_FXSetParameters(BASS_ChannelSetFX(s_mixer, BASS_FX_BFX_COMPRESSOR2, 1), &kBusCompressorParams);
            if (!s_api.asioStart(0, 0))
            {
                s_status.warning = ASIOError("Cannot start ASIO");
                return false;
            }
            const DWORD latency = s_api.asioGetLatency(FALSE);
            if (latency == static_cast<DWORD>(-1))
            {
                s_status.warning = ASIOError("Cannot query ASIO output latency");
                return false;
            }
            s_limiterDelaySec = limiterAttached ? s_limiter.delaySec(rate) : 0.0;   // only on success
            s_status.backend = AudioBackend::ASIO;
            s_status.sampleRate = rate;
            s_status.bufferSamples = s_callbackFrames.load();
            if (!s_status.bufferSamples)
                s_status.bufferSamples = info.bufpref;
            s_status.latencySec = latency / rate + s_limiterDelaySec;
            s_status.warning.clear();
            return true;
        }
        bool IsMixed(DWORD channel)
        {
            return IsASIOActive() && channel && s_api.mixChannelGetMixer(channel) == s_mixer;
        }
#endif
        void ApplyVolume()
        {
            const bool masterAfterLimiter = IsASIOActive() || s_limiterAttached;
            s_gain.store(s_isMuted ? 0.0f : static_cast<float>(s_masterVolume * s_transitionGain));
            // fast samples bypass BASS's sample volume: without the limiter the master volume is applied here
            detail::FastMixer().setGain(masterAfterLimiter ? 1.0f : s_gain.load());
            const DWORD bassVolume = masterAfterLimiter ? 10000 : (s_isMuted ? 0 : static_cast<DWORD>(s_masterVolume * s_transitionGain * 10000.0));
            TraceInitCall("BASS_SetConfig(BASS_CONFIG_GVOL_STREAM)", [&]
                          {
                              return BASS_SetConfig(BASS_CONFIG_GVOL_STREAM, bassVolume);
                          });
            TraceInitCall("BASS_SetConfig(BASS_CONFIG_GVOL_SAMPLE)", [&]
                          {
                              return BASS_SetConfig(BASS_CONFIG_GVOL_SAMPLE, bassVolume);
                          });
        }
    }

    bool Init(void* hWnd, AudioBackend audioBackend, const std::string& asioDriver, bool allowFallback)
    {
        ReportInit("BEGIN reset output state and acquire output mutex");
        s_status = {};
        s_available = false;
        s_reportedValid = false;
        {
            std::lock_guard guard(s_outputMutex);
            ++s_generation;
            s_outputFrame = 0;
            s_events = {};
            s_origins.clear();
        }
        ReportInit("END reset output state and acquire output mutex");
#ifdef _WIN32
        if (audioBackend == AudioBackend::ASIO)
        {
            ReportInit("BEGIN InitASIO");
            const bool asioReady = InitASIO(hWnd, asioDriver);
            ReportInit(asioReady ? "END InitASIO result=1" : "END InitASIO result=0");
            if (asioReady)
            {
                s_available = true;
                s_reportedValid = true;
                ApplyVolume();
                return true;
            }
            ReportInit("BEGIN close failed ASIO initialization");
            CloseASIO();
            ReportInit("END close failed ASIO initialization");
            TraceInitCall("BASS_Free(after failed ASIO initialization)", []
                          {
                              return qa::Call("BASS_Free", 0, []
                                              {
                                                  return BASS_Free();
                                              },
                                              []
                                              {
                                                  return BASS_ErrorGetCode();
                                              });
                          });
            if (!allowFallback) return false; // Test hosts must never open a physical fallback device.
            s_status.backend = AudioBackend::Default;
            s_status.driver.clear();
            s_status.sampleRate = 0;
            s_status.bufferSamples = 0;
            s_status.latencySec = 0;
        }
        if constexpr (KSM_LAZER_TIMING)
        {
            // before BASS_Init: they apply to the device being opened
            BASS_SetConfig(BASS_CONFIG_DEV_BUFFER, KSM_LAZER_DEVICE_BUFFER);
            BASS_SetConfig(BASS_CONFIG_DEV_NONSTOP, TRUE); // no restart gap when the output falls silent
        }
        const DWORD flags = audioBackend == AudioBackend::DirectSound ? BASS_DEVICE_DSOUND : 0;
        const std::string initName = "BASS_Init(device=-1, freq=" + std::to_string(kSampleRate) + ", flags=" + std::to_string(flags) + ")";
        BOOL ok = TraceInitCall(initName.c_str(), [&]
                                {
                                    return BASS_Init(-1, kSampleRate, flags, static_cast<HWND>(hWnd), nullptr);
                                });
        if (!ok && audioBackend == AudioBackend::DirectSound)
            ok = TraceInitCall("BASS_Init(DirectSound fallback to default, flags=0)", [&]
                               {
                                   return BASS_Init(-1, kSampleRate, 0, static_cast<HWND>(hWnd), nullptr);
                               });
        else if (ok && audioBackend == AudioBackend::DirectSound)
            s_status.backend = AudioBackend::DirectSound;
#else
        (void)hWnd;
        (void)audioBackend;
        (void)asioDriver;
        const BOOL ok = TraceInitCall("BASS_Init(device=-1, default)", []
                                      {
                                          return BASS_Init(-1, kSampleRate, 0, 0, nullptr);
                                      });
#endif
        if (!ok)
            return false;
        TraceInitCall("BASS_SetConfig(BASS_CONFIG_BUFFER, 200)", []
                      {
                          return BASS_SetConfig(BASS_CONFIG_BUFFER, kBufferSizeMs);
                      });
        TraceInitCall("BASS_SetConfig(BASS_CONFIG_UPDATEPERIOD, 100)", []
                      {
                          return BASS_SetConfig(BASS_CONFIG_UPDATEPERIOD, KSM_LAZER_TIMING ? 5 : kUpdatePeriodMs);
                      });
        TraceInitCall("BASS_SetConfig(BASS_CONFIG_FLOATDSP, true)", []
                      {
                          return BASS_SetConfig(BASS_CONFIG_FLOATDSP, TRUE);
                      });
        TraceInitCall("BASS_SetConfig(BASS_CONFIG_UPDATETHREADS, 2)", []
                      {
                          return BASS_SetConfig(BASS_CONFIG_UPDATETHREADS, kUpdateThreads);
                      });
        if (!TraceInitCall("BASS_FX_GetVersion()", []
                           {
                               return BASS_FX_GetVersion();
                           }))
        {
            TraceInitCall("BASS_Free(after BASS_FX failure)", []
                          {
                              return qa::Call("BASS_Free", 0, []
                                              {
                                                  return BASS_Free();
                                              },
                                              []
                                              {
                                                  return BASS_ErrorGetCode();
                                              });
                          });
            return false;
        }
        BASS_INFO info{};
        if (TraceInitCall("BASS_GetInfo()", [&]
                          {
                              return BASS_GetInfo(&info);
                          }))
        {
            s_status.sampleRate = info.freq;
            s_status.latencySec = info.latency / 1000.0;
            s_reportedValid = info.latency > 0;
        }
        BASS_DEVICEINFO device{};
        const DWORD deviceId = TraceInitCall("BASS_GetDevice()", []
                                             {
                                                 return BASS_GetDevice();
                                             });
        const std::string deviceName = "BASS_GetDeviceInfo(device=" + std::to_string(deviceId) + ")";
        if (TraceInitCall(deviceName.c_str(), [&]
                          {
                              return BASS_GetDeviceInfo(deviceId, &device);
                          }) &&
            device.name)
            s_status.driver = device.name;
        s_deviceMix = BASS_StreamCreate(0, 0, 0, STREAMPROC_DEVICE, nullptr);
        BASS_CHANNELINFO ci{};
        if (KSM_MASTER_LIMITER && s_deviceMix && BASS_ChannelGetInfo(s_deviceMix, &ci)) {
            s_limiter.reset(ci.freq, ci.chans, MasterLimiter::Params{});
            // BASS_FXSetParameters(BASS_ChannelSetFX(s_deviceMix, BASS_FX_BFX_COMPRESSOR2, 1), &kBusCompressorParams);
            if (BASS_ChannelSetDSP(s_deviceMix, MasterLimiterDSP, &s_limiter, 0)) {
                s_limiterDelaySec = s_limiter.delaySec(ci.freq);
                s_status.latencySec += s_limiterDelaySec;
                s_limiterAttached = true;
            }
        }
        BASS_CHANNELINFO fastInfo{};
        if (KSM_LAZER_FAST_SE && s_deviceMix && BASS_ChannelGetInfo(s_deviceMix, &fastInfo) && (fastInfo.flags & BASS_SAMPLE_FLOAT))
        {
            auto& mixer = detail::FastMixer();
            mixer.start(fastInfo.freq, static_cast<int>(fastInfo.chans));
            // priority 1: before the limiter (0), so the sound effects are limited with the music
            s_fastAttached = BASS_ChannelSetDSP(s_deviceMix, FastSamplesDSP, &mixer, 1) != 0;
            if (!s_fastAttached)
                mixer.stop();
            else
                FastSamplesLookaheadSec(); // initial latency setting
        }
        s_available = true;
        ReportInit("BEGIN ApplyVolume");
        ApplyVolume();
        ReportInit("END ApplyVolume");
        return true;
    }
    double SELatencySec()
    {
#ifdef _WIN32
        constexpr double kOfficialSELatencySec = 0.070;
#else
        constexpr double kOfficialSELatencySec = 0.035;
#endif
        return KSM_LAZER_TIMING ? KSM_LAZER_SE_LEAD_MS / 1000.0 : kOfficialSELatencySec;
    }

    bool InitWithTrace(void* hWnd, AudioBackend backend, const std::string& driver,
                       const std::function<void(const char*)>& observer, bool allowFallback)
    {
        const InitTraceScope trace{ observer };
        return Init(hWnd, backend, driver, allowFallback);
    }

    AudioLatencySnapshot GetAudioLatencySnapshot()
    {
        std::lock_guard guard(s_outputMutex);
        AudioLatencySnapshot value;
        value.available = s_available;
        value.output = GetAudioOutputStatus();
        value.reportedValid = s_reportedValid && s_available;
        value.outputFrame = s_outputFrame;
        value.generation = s_generation;
        value.scheduledEvents = s_scheduledEvents;
        value.lateEvents = s_lateEvents;
        value.rejectedEvents = s_rejectedEvents;
        if (IsASIOActive() && value.output.sampleRate > 0 && value.output.bufferSamples > 0)
        {
            value.predictionValid = value.reportedValid;
            value.blockSec = value.output.bufferSamples / value.output.sampleRate;
            value.predictedMinSec = value.output.latencySec;
            value.predictedMeanSec = value.predictedMinSec + value.blockSec * 0.5;
            value.predictedMaxSec = value.predictedMinSec + value.blockSec;
        }
        if (IsASIOActive() && value.output.sampleRate > 0)
            value.renderToAudibleSec = static_cast<double>(detail::RenderToAudibleFrames()) / value.output.sampleRate;
        return value;
    }
    void SetOutputTransitionGain(double gain)
    {
        s_transitionGain = std::clamp(gain, 0.0, 1.0);
        ApplyVolume();
    }
    OutputBatchLock::OutputBatchLock()
        : m_locked(IsASIOActive())
    {
        if (m_locked)
            detail::LockOutput();
    }
    OutputBatchLock::~OutputBatchLock()
    {
        if (m_locked)
            detail::UnlockOutput();
    }
    void CancelScheduledSounds()
    {
        detail::CancelSample(nullptr);
        if (s_fastAttached)
            detail::FastMixer().cancelPending();
    }
    bool FastSamplesActive()
    {
        return s_fastAttached && detail::FastMixer().running();
    }
    double FastSamplesLookaheadSec()
    {
        auto& mixer = detail::FastMixer();
        const double period = mixer.periodSec() > 0 ? mixer.periodSec() : 0.010;
        const double latency = (std::max)(0.0, SELatencySec() - 0.5 * period + KSM_LAZER_SE_TRIM_MS / 1000.0);
        mixer.setOutputLatency(latency);
        return latency + 2.0 * period + 0.005;
    }
    namespace
    {
        void ReleaseOutput(const std::function<void(const char*)>& progress);
    }
    AudioOutputChangeResult ApplyOutputChange(void* window, const AudioOutputRequest& request)
    {
        AudioOutputChangeResult result;
        const auto previous = s_status;
        if (s_available && request.backend == previous.backend &&
            (request.backend != AudioBackend::ASIO || request.driver.empty() || request.driver == previous.driver))
        {
            result.success = result.available = true;
            return result;
        }
        const auto progress = [&](const char* phase)
        {
            if (request.progress)
            {
                try
                {
                    request.progress(phase);
                }
                catch (...)
                {
                }
            }
        };
        const InitTraceScope initTrace{ request.progress };
        progress("capture playback state");
        const auto resources = detail::ResourceSnapshot();
        for (const auto& resource : resources)
            resource.capture();
        auto release = [&]
        {
            ReleaseOutput(progress);
        };
        auto rebuild = [&]
        {
            OutputBatchLock lock;
            progress("rebuild streams and samples");
            for (const auto& resource : resources)
                resource.rebuild();
            progress("resume playback");
            for (const auto& resource : resources)
                resource.resume();
#ifdef _WIN32
            if (IsASIOActive())
                s_lastCallback = GetTickCount64();
#endif
        };
        release();
        try
        {
            progress("initialize selected output");
            if (!Init(window, request.backend, request.driver) || s_status.backend != request.backend)
                throw std::runtime_error(s_status.warning.empty() ? "Cannot initialize selected output" : s_status.warning);
            rebuild();
            result.success = result.available = true;
            progress("complete");
            return result;
        }
        catch (const std::exception& error)
        {
            result.error = error.what();
        }
        release();
        try
        {
            progress("restore previous output");
            if (!Init(window, previous.backend, previous.backend == AudioBackend::ASIO ? previous.driver : "") || s_status.backend != previous.backend)
                throw std::runtime_error("Previous output unavailable");
            rebuild();
            result.restoredPrevious = result.available = true;
            return result;
        }
        catch (const std::exception& error)
        {
            result.error += std::string("; restore: ") + error.what();
        }
        release();
        try
        {
            progress("initialize fallback output");
            if (!Init(window))
                throw std::runtime_error("Default output unavailable");
            rebuild();
            result.available = true;
            return result;
        }
        catch (const std::exception& error)
        {
            result.error += std::string("; default: ") + error.what();
        }
        release();
        return result;
    }
    bool IsASIOActive()
    {
#ifdef _WIN32
        return s_asioInitialized && s_mixer && s_status.backend == AudioBackend::ASIO;
#else
        return false;
#endif
    }
    std::vector<std::string> GetASIODrivers()
    {
        std::vector<std::string> drivers;
#ifdef _WIN32
        if (!LoadASIO())
            return drivers;
        BASS_ASIO_DEVICEINFO info{};
        for (DWORD i = 0; s_api.asioGetDeviceInfo(i, &info); ++i)
            drivers.push_back(UTF8(reinterpret_cast<const wchar_t*>(info.name)));
#endif
        return drivers;
    }
    const AudioOutputStatus& GetAudioOutputStatus()
    {
#ifdef _WIN32
        if (IsASIOActive() && s_callbackFrames.load())
            s_status.bufferSamples = s_callbackFrames.load();
#endif
        return s_status;
    }
    std::string GetAudioOutputFailure()
    {
#ifdef _WIN32
        if (IsASIOActive())
        {
            if (s_reset.load())
                return "ASIO driver requested a reset or changed sample rate. Restart the game after adjusting the driver.";
            if (s_callbackError.load())
                return "ASIO mixer failed to supply audio.";
            if (GetTickCount64() - s_lastCallback.load() > 2000 || !s_api.asioIsStarted())
                return "ASIO output stopped. Check the audio interface connection and restart the game.";
        }
#endif
        return {};
    }
    namespace
    {
        void ReleaseOutput(const std::function<void(const char*)>& progress)
        {
            const auto report = [&](const char* phase)
            {
                if (progress)
                    progress(phase);
            };
#ifdef _WIN32
            report("stop ASIO callbacks");
            if (s_asioInitialized && s_api.asioIsStarted())
                qa::Call("BASS_ASIO_Stop", 0, [&]
                         {
                             return s_api.asioStop();
                         },
                         [&]
                         {
                             return s_api.asioErrorGetCode();
                         });
#endif
            report("release streams and samples");
            CancelScheduledSounds();
            for (const auto& resource : detail::ResourceSnapshot())
                resource.release();
#ifdef _WIN32
            report("close ASIO device and mixer");
            CloseASIO();
#endif
            report("free BASS output");
            qa::Call("BASS_Free", 0, []
                     {
                         return BASS_Free();
                     },
                     []
                     {
                         return BASS_ErrorGetCode();
                     });
            s_limiterAttached = false;
            if (s_fastAttached)
            {
                detail::FastMixer().stop(); // the device mix is gone: no render() any more
                s_fastAttached = false;
            }
            s_deviceMix = 0;
            s_limiterDelaySec = 0;
            s_available = false;
            s_reportedValid = false;
            s_status = {};
            CancelScheduledSounds();
        }
    }
    void Terminate()
    {
        qa::Scope terminate{ "audio.Terminate", true };
        ReleaseOutput({});
    }
    int GetLastErrorCode()
    {
        return BASS_ErrorGetCode();
    }
    void SetMute(bool value)
    {
        s_isMuted = value;
        ApplyVolume();
    }
    void SetMasterVolume(double value)
    {
        s_masterVolume = std::isfinite(value) ? std::clamp(value, 0.0, 1.0) : 1.0;
        ApplyVolume();
    }
    namespace detail
    {
        void ForgetChannel(DWORD channel)
        {
            qa::Scope wait{ "ForgetChannel.wait_mutex", true, channel };
            std::lock_guard guard(s_outputMutex);
            s_origins.erase(channel);
        }
        void LockOutput()
        {
            qa::Scope wait{ "output.wait_mutex" };
            s_outputMutex.lock();
        }
        void UnlockOutput()
        {
            s_outputMutex.unlock();
        }
        double SecondsSinceOutputCallback() 
        {
            const LONGLONG stamp = s_callbackQpc.load(std::memory_order_acquire);
            if (!stamp) return 0.0;
            LARGE_INTEGER now, freq; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&freq);
            return static_cast<double>(now.QuadPart - stamp) / freq.QuadPart;
        }
        double LimiterDelaySec() { return s_limiterDelaySec; }
        FastSampleMixer& FastMixer()
        {
            // process lifetime, like OutputResources(): samples can be released after static destruction starts
            static auto* mixer = new FastSampleMixer;
            return *mixer;
        }
        // Frames from the mixer's current position (end of the last rendered block) to the audible one
        std::uint64_t RenderToAudibleFrames()
        {
            const double latency = s_status.latencySec * s_status.sampleRate;
#if KSM_ASIO_AUDIBLE_BLOCK_FIX
            std::uint64_t block = s_callbackFrames.load(std::memory_order_relaxed);
            if (!block)
                block = s_status.bufferSamples;
#else
            const std::uint64_t block = 0;
#endif
            return static_cast<std::uint64_t>(latency) + block;
        }
        std::uint64_t OutputFrame()
        {
            return s_outputFrame;
        }
        std::uint64_t OutputGeneration()
        {
            return s_generation;
        }
        bool ScheduleSample(const Sample* sample, std::uint64_t frame, double volume)
        {
            std::lock_guard guard(s_outputMutex);
            if (!IsASIOActive())
                return false;
            for (auto& event : s_events)
                if (!event.owner)
                {
                    if (frame < s_outputFrame)
                        ++s_lateEvents;
                    event = { sample, (std::max)(frame, s_outputFrame), volume };
                    ++s_scheduledEvents;
                    return true;
                }
            ++s_rejectedEvents;
            return false;
        }
        void CancelSample(const Sample* sample)
        {
            qa::Scope wait{ "CancelSample.wait_mutex" };
            std::lock_guard guard(s_outputMutex);
            for (auto& event : s_events)
                if (!sample || event.owner == sample)
                    event.owner = nullptr;
        }
        bool AttachOutputChannel(DWORD channel)
        {
            qa::Scope attach{ "mixer.AttachOutputChannel", true, channel };
#ifdef _WIN32
            if (IsASIOActive())
            {
                std::lock_guard guard(s_outputMutex);
                if (!s_api.mixStreamAddChannel(s_mixer, channel,
                                               BASS_MIXER_CHAN_PAUSE | BASS_MIXER_CHAN_BUFFER | BASS_MIXER_CHAN_NORAMP | BASS_MIXER_CHAN_NORAMPIN | BASS_MIXER_CHAN_DOWNMIX))
                    return false;
                s_origins[channel] = { 0, s_outputFrame, 0, true };
                return true;
            }
#endif
            return true;
        }
        bool PlayOutputChannel(DWORD channel, bool restart)
        {
            qa::Scope qaHelper{ "PlayOutputChannel.wait_mutex" };
            std::lock_guard guard(s_outputMutex);
            qa::Phase("PlayOutputChannel.native");
#ifdef _WIN32
            if (IsMixed(channel))
            {
                auto it = s_origins.find(channel);
                if (restart || s_api.mixChannelIsActive(channel) == BASS_ACTIVE_STOPPED)
                {
                    if (!s_api.mixChannelSetPosition(channel, 0, BASS_POS_BYTE))
                        return false;
                    if (it != s_origins.end())
                        it->second = { 0, s_outputFrame, 0, false };
                }
                else if (it != s_origins.end() && it->second.paused)
                {
                    const auto position = it->second.pausedPosition;
                    if (!s_api.mixChannelSetPosition(channel, position, BASS_POS_BYTE))
                        return false;
                    it->second = { position, s_outputFrame, position, false };
                }
                return s_api.mixChannelFlags(channel, 0, BASS_MIXER_CHAN_PAUSE) != static_cast<DWORD>(-1);
            }
#endif
            return BASS_ChannelPlay(channel, restart) != FALSE;
        }
        bool PauseOutputChannel(DWORD channel)
        {
            qa::Scope qaHelper{ "PauseOutputChannel.wait_mutex" };
            std::lock_guard guard(s_outputMutex);
            qa::Phase("PauseOutputChannel.native");
#ifdef _WIN32
            if (IsMixed(channel))
            {
                const QWORD position = OutputChannelGetPosition(channel);
                const bool ok = s_api.mixChannelFlags(channel, BASS_MIXER_CHAN_PAUSE, BASS_MIXER_CHAN_PAUSE) != static_cast<DWORD>(-1);
                const auto it = s_origins.find(channel);
                if (ok && it != s_origins.end())
                {
                    it->second.pausedPosition = position;
                    it->second.paused = true;
                }
                return ok;
            }
#endif
            return BASS_ChannelPause(channel) != FALSE;
        }
        bool StopOutputChannel(DWORD channel)
        {
            qa::Scope qaHelper{ "StopOutputChannel.wait_mutex" };
            std::lock_guard guard(s_outputMutex);
            qa::Phase("StopOutputChannel.native");
#ifdef _WIN32
            if (IsMixed(channel))
            {
                PauseOutputChannel(channel);
                return OutputChannelSetPosition(channel, 0);
            }
#endif
            return BASS_ChannelStop(channel) != FALSE;
        }
        DWORD OutputChannelIsActive(DWORD channel)
        {
            qa::Scope qaHelper{ "OutputChannelIsActive.wait_mutex" };
            std::lock_guard guard(s_outputMutex);
            qa::Phase("OutputChannelIsActive.native");
#ifdef _WIN32
            if (IsMixed(channel))
                return s_api.mixChannelIsActive(channel);
#endif
            return BASS_ChannelIsActive(channel);
        }
        QWORD OutputChannelGetRenderPosition(DWORD channel)
        {
            qa::Scope qaHelper{ "OutputChannelGetRenderPosition.wait_mutex" };
            std::lock_guard guard(s_outputMutex);
            qa::Phase("OutputChannelGetRenderPosition.native");
#ifdef _WIN32
            if (IsMixed(channel))
            {
                // The decoder can prefetch during resampling/tempo processing. Use the mixer
                // timeline at zero delay, not the raw decoder cursor, for sample scheduling.
                const QWORD position = s_api.mixChannelGetPositionEx(channel, BASS_POS_BYTE, 0);
                if (position != static_cast<QWORD>(-1))
                    return position;
            }
#endif
            return BASS_ChannelGetPosition(channel, BASS_POS_BYTE);
        }
        QWORD OutputChannelGetPosition(DWORD channel)
        {
            qa::Scope qaHelper{ "OutputChannelGetPosition.wait_mutex" };
            std::lock_guard guard(s_outputMutex);
            qa::Phase("OutputChannelGetPosition.native");
#ifdef _WIN32
            if (IsMixed(channel))
            {
                const auto origin = s_origins.find(channel);
                if (origin != s_origins.end())
                {
                    if (origin->second.paused)
                        return origin->second.pausedPosition;
                    if ((s_outputFrame - origin->second.frame) < RenderToAudibleFrames())
                        return origin->second.position;
                }
                if (s_api.mixChannelFlags(channel, 0, 0) & BASS_MIXER_CHAN_PAUSE)
                    return BASS_ChannelGetPosition(channel, BASS_POS_BYTE);
                const DWORD delay = static_cast<DWORD>(RenderToAudibleFrames()) * 2 * sizeof(float);
                const QWORD pos = s_api.mixChannelGetPositionEx(channel, BASS_POS_BYTE, delay);
                // At startup/after seek, history may not yet cover the output latency.
                if (pos != static_cast<QWORD>(-1))
                    return pos;
                const QWORD decoded = BASS_ChannelGetPosition(channel, BASS_POS_BYTE);
                if (decoded == static_cast<QWORD>(-1))
                    return 0;
                const QWORD sourceDelay = BASS_ChannelSeconds2Bytes(channel, static_cast<double>(RenderToAudibleFrames()) / s_status.sampleRate);
                return decoded > sourceDelay ? decoded - sourceDelay : 0;
            }
#endif
            return BASS_ChannelGetPosition(channel, BASS_POS_BYTE);
        }
        bool OutputChannelSetPosition(DWORD channel, QWORD pos)
        {
            qa::Scope qaHelper{ "OutputChannelSetPosition.wait_mutex" };
            std::lock_guard guard(s_outputMutex);
            qa::Phase("OutputChannelSetPosition.native");
#ifdef _WIN32
            if (IsMixed(channel))
            {
                const bool ok = s_api.mixChannelSetPosition(channel, pos, BASS_POS_BYTE) != FALSE;
                const auto it = s_origins.find(channel);
                if (ok && it != s_origins.end())
                    it->second = { pos, s_outputFrame, pos, it->second.paused };
                return ok;
            }
#endif
            return BASS_ChannelSetPosition(channel, pos, BASS_POS_BYTE) != FALSE;
        }
        DWORD OutputChannelGetData(DWORD channel, void* buffer, DWORD length)
        {
#ifdef _WIN32
            if (IsMixed(channel))
                return s_api.mixChannelGetData(channel, buffer, length);
#endif
            return BASS_ChannelGetData(channel, buffer, length);
        }
    }
}
