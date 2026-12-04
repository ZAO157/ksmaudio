#include "ksmaudio/ksmaudio.hpp"
#include "ksmaudio/MasterLimiter.hpp"
#include "ksmaudio/DenormalGuard.hpp"
#include "bass.h"
#include "FastSamples.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>

// KSM_MASTER_LIMITER (default true): the master limiter on the device mix (MasterLimiter.hpp). false: no limiter,
// master volume through BASS's global volumes as in the official build. Read only in this file.
#include "LazerTiming.hpp" // KSM_LAZER_TIMING / KSM_LAZER_BUFFER / KSM_LAZER_SE_LEAD_MS / KSM_LAZER_FAST_SE

#ifndef KSM_MASTER_LIMITER
#define KSM_MASTER_LIMITER true
#endif

namespace ksmaudio
{
	namespace
	{
		double s_masterVolume = 1.0;
		constexpr DWORD kLazerDeviceBufferMs = KSM_LAZER_DEVICE_BUFFER;
		constexpr DWORD kLazerUpdatePeriodMs = 5;
		bool s_isMuted = false;

		// Master limiter on BASS's device mix stream (the final mix of every stream and sample).
		// Master volume is applied after the limiter, so the volume setting doesn't change how hard it limits.
		MasterLimiter s_limiter;
		std::atomic<float> s_postGain{ 1.0f };          // master volume applied after the limiter
		std::atomic<bool> s_limiterAttached{ false };
		std::atomic<double> s_limiterDelaySec{ 0.0 };   // 0 unless the limiter is really attached
		HSTREAM s_deviceMix = 0;

		// Fast samples (KSM_LAZER_FAST_SE): the voice mixer runs as a DSP on the same device mix, at priority 1, i.e.
		// before the limiter (priority 0), so sound effects are limited together with the music.
		std::atomic<bool> s_fastAttached{ false };
		std::atomic<bool> s_deviceMixReady{ false }; // AttachDeviceMix() ran on the current device mix stream
		DWORD s_fastRate = 0;  // format the registered sample PCM was converted to (0 = mixer never started)
		DWORD s_fastChans = 0;

		void CALLBACK FastSamplesDSP(HDSP, DWORD, void* buffer, DWORD length, void* user)
		{
			const detail::DenormalGuard denormalGuard;
			const auto now = std::chrono::steady_clock::now();
			auto* mixer = static_cast<detail::FastSampleMixer*>(user);
			const DWORD frames = length / (sizeof(float) * static_cast<DWORD>(mixer->channels()));
			mixer->render(static_cast<float*>(buffer), frames,
				std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
		}

		void DetachFastSamples()
		{
			if (s_fastAttached.exchange(false))
			{
				detail::FastMixer().stop(); // no render() any more: samples fall back to BASS until re-attached
			}
		}

		void CALLBACK MasterLimiterDSP(HDSP, DWORD, void* buffer, DWORD length, void* user)
		{
			const detail::DenormalGuard denormalGuard;
			auto* lim = static_cast<MasterLimiter*>(user);
			auto* buf = static_cast<float*>(buffer); // the device mix stream is always floating-point
			const DWORD n = length / sizeof(float);
			lim->process(buf, n / lim->channels());
			const float g = s_postGain.load(std::memory_order_relaxed);
			if (g != 1.0f)
			{
				for (DWORD i = 0; i < n; ++i)
				{
					buf[i] *= g;
				}
			}
		}

		void ApplyVolume()
		{
			const double volume = s_isMuted ? 0.0 : s_masterVolume;
			s_postGain.store(static_cast<float>(volume), std::memory_order_relaxed);

			// Fast samples bypass BASS's sample volume: without the limiter the master volume is applied by the mixer
			detail::FastMixer().setGain(s_limiterAttached.load() ? 1.0f : static_cast<float>(volume));

			// With the limiter attached, BASS's global volumes stay at full scale (the DSP applies the volume);
			// without it, fall back to the original behaviour.
			const DWORD bassVolume = s_limiterAttached.load() ? 10000 : static_cast<DWORD>(volume * 10000.0);
			BASS_SetConfig(BASS_CONFIG_GVOL_STREAM, bassVolume);
			BASS_SetConfig(BASS_CONFIG_GVOL_SAMPLE, bassVolume);
		}

		// BASS frees the device mix stream (and its DSP) when the device's output format changes.
		// Mark the limiter and the fast samples detached here; AttachDeviceMix() re-creates them on the next call.
		void CALLBACK DeviceMixFreed(HSYNC, DWORD, DWORD, void*)
		{
			s_deviceMixReady.store(false);
			DetachFastSamples();
			s_limiterAttached.store(false);
			s_limiterDelaySec.store(0.0);
			// the DSP no longer applies the master volume: hand it back to BASS's global volumes right away
			const DWORD bassVolume = static_cast<DWORD>(s_postGain.load(std::memory_order_relaxed) * 10000.0f);
			BASS_SetConfig(BASS_CONFIG_GVOL_STREAM, bassVolume);
			BASS_SetConfig(BASS_CONFIG_GVOL_SAMPLE, bassVolume);
		}

		// The master limiter and/or the fast-sample mixer on BASS's device mix stream (STREAMPROC_DEVICE), once per
		// device mix stream: s_deviceMixReady is cleared when BASS frees it (DeviceMixFreed) and on Terminate().
		void AttachDeviceMix()
		{
			if (!(KSM_MASTER_LIMITER || KSM_LAZER_FAST_SE) || s_deviceMixReady.load())
			{
				return;
			}
			s_deviceMix = BASS_StreamCreate(0, 0, 0, STREAMPROC_DEVICE, nullptr);
			BASS_CHANNELINFO ci{};
			if (s_deviceMix == 0 || !BASS_ChannelGetInfo(s_deviceMix, &ci))
			{
				return; // not available: keep the original volume path, no limiter, samples on BASS
			}
			if (KSM_MASTER_LIMITER && !s_limiterAttached.load())
			{
				s_limiter.reset(ci.freq, static_cast<int>(ci.chans), MasterLimiter::Params{});
				if (BASS_ChannelSetDSP(s_deviceMix, MasterLimiterDSP, &s_limiter, 0) != 0)
				{
					s_limiterDelaySec.store(s_limiter.delaySec(ci.freq));
					s_limiterAttached.store(true);
				}
			}
			// Fast samples: float device mix only (the DSP mixes float PCM). Samples already registered were converted
			// to the first format; if the device comes back in another format, they stay on BASS (no mixer).
			const bool formatOk = s_fastRate == 0 || (s_fastRate == ci.freq && s_fastChans == ci.chans);
			if (KSM_LAZER_FAST_SE && !s_fastAttached.load() && (ci.flags & BASS_SAMPLE_FLOAT) && ci.chans > 0 && formatOk)
			{
				auto& mixer = detail::FastMixer();
				mixer.start(ci.freq, static_cast<int>(ci.chans));
				if (BASS_ChannelSetDSP(s_deviceMix, FastSamplesDSP, &mixer, 1) != 0)
				{
					s_fastRate = ci.freq;
					s_fastChans = ci.chans;
					s_fastAttached.store(true);
					FastSamplesLookaheadSec(); // initial latency setting
				}
				else
				{
					mixer.stop();
				}
			}
			BASS_ChannelSetSync(s_deviceMix, BASS_SYNC_FREE, 0, DeviceMixFreed, nullptr);
			s_deviceMixReady.store(true);
		}
	}

	bool Init(void* hWnd, AudioBackend audioBackend)
	{
		if constexpr (KSM_LAZER_TIMING)
		{
			// before BASS_Init: they apply to the device being opened
			BASS_SetConfig(BASS_CONFIG_DEV_BUFFER, kLazerDeviceBufferMs);
			BASS_SetConfig(BASS_CONFIG_DEV_NONSTOP, TRUE); // no restart gap when the output falls silent
		}
#ifdef _WIN32
		const DWORD flags = audioBackend == AudioBackend::DirectSound ? BASS_DEVICE_DSOUND : 0;
		BOOL ok = BASS_Init(-1/* default device */, kSampleRate, flags, static_cast<HWND>(hWnd), nullptr);
		if (!ok)
		{
			if (audioBackend != AudioBackend::DirectSound)
			{
				return false;
			}
			// 初期化失敗時はDirectSound指定を外して再試行
			ok = BASS_Init(-1/* default device */, kSampleRate, 0, static_cast<HWND>(hWnd), nullptr);
		}
#else
		(void)hWnd;
		(void)audioBackend;
		const BOOL ok = BASS_Init(-1/* default device */, kSampleRate, 0, 0, nullptr);
#endif
		if (!ok)
		{
			return false;
		}
		BASS_SetConfig(BASS_CONFIG_BUFFER, kBufferSizeMs);
		BASS_SetConfig(BASS_CONFIG_UPDATEPERIOD, KSM_LAZER_TIMING ? kLazerUpdatePeriodMs : kUpdatePeriodMs);

		BASS_SetConfig(BASS_CONFIG_FLOATDSP, TRUE);
		BASS_SetConfig(BASS_CONFIG_UPDATETHREADS, kUpdateThreads);

		// bass_fx.dllをロードするために呼ぶ必要あり(失敗時は0が返る)
		if (BASS_FX_GetVersion() == 0)
		{
			BASS_Free();
			return false;
		}

		AttachDeviceMix();
		ApplyVolume();
		return true;
	}

	void Terminate()
	{
		s_deviceMixReady.store(false);
		DetachFastSamples();
		s_limiterAttached.store(false);
		s_limiterDelaySec.store(0.0);
		s_deviceMix = 0;
		BASS_Free();
	}

	int GetLastErrorCode()
	{
		return BASS_ErrorGetCode();
	}

	void SetMute(bool isMute)
	{
		s_isMuted = isMute;
		ApplyVolume();
	}

	void SetMasterVolume(double volume)
	{
		s_masterVolume = volume;
		ApplyVolume();
	}

	void EnsureMasterLimiter()
	{
		if (!s_deviceMixReady.load())
		{
			AttachDeviceMix();
			ApplyVolume();
		}
	}

	double MasterLimiterDelaySec()
	{
		return s_limiterDelaySec.load();
	}

	double SELatencySec()
	{
#ifdef _WIN32
		constexpr double kOfficialSELatencySec = 0.070;
#else
		constexpr double kOfficialSELatencySec = 0.035;
#endif
		if constexpr (KSM_LAZER_TIMING)
		{
			return KSM_LAZER_SE_LEAD_MS / 1000.0;
		}
		return kOfficialSELatencySec;
	}

	float TakeMasterLimiterMinGain()
	{
		return s_limiterAttached.load() ? s_limiter.takeMinGain() : 1.0f;
	}

	void CancelScheduledSounds()
	{
		if (s_fastAttached.load())
		{
			detail::FastMixer().cancelPending();
		}
	}

	bool FastSamplesActive()
	{
		return s_fastAttached.load() && detail::FastMixer().running();
	}

	double FastSamplesLookaheadSec()
	{
		auto& mixer = detail::FastMixer();
		const double period = mixer.periodSec() > 0 ? mixer.periodSec() : 0.010;
		const double latency = (std::max)(0.0, SELatencySec() - 0.5 * period + KSM_LAZER_SE_TRIM_MS / 1000.0);
		mixer.setOutputLatency(latency);
		return latency + 2.0 * period + 0.005;
	}

	namespace detail
	{
		FastSampleMixer& FastMixer()
		{
			// process lifetime: samples can be released after static destruction starts
			static auto* mixer = new FastSampleMixer;
			return *mixer;
		}
	}
}
