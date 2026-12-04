#include "ksmaudio/ksmaudio.hpp"
#include "ksmaudio/MasterLimiter.hpp"
#include "ksmaudio/DenormalGuard.hpp"
#include "bass.h"
#include <atomic>

// KSM_MASTER_LIMITER (default true): the master limiter on the device mix (MasterLimiter.hpp). false: no limiter,
// master volume through BASS's global volumes as in the official build. Read only in this file.
#include "LazerTiming.hpp" // KSM_LAZER_TIMING / KSM_LAZER_BUFFER / KSM_LAZER_SE_LEAD_MS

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

			// With the limiter attached, BASS's global volumes stay at full scale (the DSP applies the volume);
			// without it, fall back to the original behaviour.
			const DWORD bassVolume = s_limiterAttached.load() ? 10000 : static_cast<DWORD>(volume * 10000.0);
			BASS_SetConfig(BASS_CONFIG_GVOL_STREAM, bassVolume);
			BASS_SetConfig(BASS_CONFIG_GVOL_SAMPLE, bassVolume);
		}

		// BASS frees the device mix stream (and its DSP) when the device's output format changes.
		// Mark the limiter detached here; AttachLimiter() re-creates it on the next call.
		void CALLBACK DeviceMixFreed(HSYNC, DWORD, DWORD, void*)
		{
			s_limiterAttached.store(false);
			s_limiterDelaySec.store(0.0);
			// the DSP no longer applies the master volume: hand it back to BASS's global volumes right away
			const DWORD bassVolume = static_cast<DWORD>(s_postGain.load(std::memory_order_relaxed) * 10000.0f);
			BASS_SetConfig(BASS_CONFIG_GVOL_STREAM, bassVolume);
			BASS_SetConfig(BASS_CONFIG_GVOL_SAMPLE, bassVolume);
		}

		void AttachLimiter()
		{
			if (!KSM_MASTER_LIMITER || s_limiterAttached.load())
			{
				return;
			}
			s_deviceMix = BASS_StreamCreate(0, 0, 0, STREAMPROC_DEVICE, nullptr);
			BASS_CHANNELINFO ci{};
			if (s_deviceMix == 0 || !BASS_ChannelGetInfo(s_deviceMix, &ci))
			{
				return; // not available: keep the original volume path, no limiter
			}
			s_limiter.reset(ci.freq, static_cast<int>(ci.chans), MasterLimiter::Params{});
			if (BASS_ChannelSetDSP(s_deviceMix, MasterLimiterDSP, &s_limiter, 0) == 0)
			{
				return;
			}
			BASS_ChannelSetSync(s_deviceMix, BASS_SYNC_FREE, 0, DeviceMixFreed, nullptr);
			s_limiterDelaySec.store(s_limiter.delaySec(ci.freq));
			s_limiterAttached.store(true);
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

		AttachLimiter();
		ApplyVolume();
		return true;
	}

	void Terminate()
	{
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
		if (!s_limiterAttached.load())
		{
			AttachLimiter();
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
}
