#pragma once
#include <memory>
#include <vector>
#include <string>
#include <chrono>
#include <optional>
#include <map>
#include <cstdint>
#include "ksmaudio/Backend.hpp"
#include "ksmaudio/AudioEffect/AudioEffect.hpp"

namespace ksmaudio
{
	class BgmCompressor;
	using SecondsF = std::chrono::duration<double>;
	using Duration = SecondsF;

	struct AudioClockSnapshot
	{
		double renderPositionSec = 0;
		double audiblePositionSec = 0;
		std::uint64_t outputFrame = 0;
		std::uint64_t generation = 0;
		bool valid = false;
		bool playing = false;
		double sinceCallbackSec = 0;
	};

	class Stream
	{
	private:
#ifdef KSMAUDIO_BACKEND_BASS
		std::unique_ptr<std::vector<char>> m_preloadedBinary;
		std::optional<HSTREAM> m_hStreamSource; // テンポ変更時のみ使用
		HSTREAM m_hStream = 0;
		bool m_restorePlaying = false, m_restoreValid = false;
		SecondsF m_restorePosition{ 0 };
		mutable std::uint64_t m_generation = 0;
		struct EffectRegistration
		{
			AudioEffect::IAudioEffect* effect;
			int priority;
			HDSP native;
		};
		mutable std::map<HDSP, EffectRegistration> m_effects;
		mutable HDSP m_nextEffect = 1;
		void registerResource();
		void releaseNative();
		void rebuildNative();
		double m_playbackSpeed;
		BASS_CHANNELINFO m_info;
		double m_volume;
		bool m_muted;
		bool m_decode;
		std::string m_filePath;
		bool m_compressor = false, m_preload = false, m_loop = false;
		HFX m_hVolumeAmplifyFX = 0; // 100%超音量用のBASS_FX_BFX_VOLUMEエフェクト
		std::unique_ptr<BgmCompressor> m_bgmCompressor; // music compressor (KSM_BGM_COMPRESSOR; null otherwise); same layout either way
		// interpolated clock (KSM_LAZER_TIMING, non-ASIO; unused otherwise, same layout either way)
		mutable double m_clockSec = 0.0;
		mutable double m_clockRawSec = -1.0;
		mutable std::chrono::steady_clock::time_point m_clockWall{};
#else
		class Impl;
		std::unique_ptr<Impl> m_impl;
#endif

		void applyVolume();

	public:
		explicit Stream(const std::string& filePath, double volume = 1.0, bool enableCompressor = false, bool preload = false, bool loop = false, double playbackSpeed = 1.0, bool decode = false);

		~Stream();

		Stream(const Stream&) = delete;

		Stream& operator=(const Stream&) = delete;

#ifdef KSMAUDIO_BACKEND_BASS
		// Research candidate: explicit ownership transfer; never default-move BASS handles.
		Stream(Stream&& other) noexcept;
		Stream& operator=(Stream&& other) noexcept;
#else
		Stream(Stream&&) = delete;
		Stream& operator=(Stream&&) = delete;
#endif

		void play() const;

		void pause() const;

		void stop() const;

		void updateManually() const;

		SecondsF posSec() const;

		AudioClockSnapshot clockSnapshot() const;

		void seekPosSec(SecondsF time) const;

		Duration duration() const;

		HDSP addAudioEffect(AudioEffect::IAudioEffect* pAudioEffect, int priority) const;

		void removeAudioEffect(HDSP hDSP) const;

		void setFadeIn(Duration duration) const;

		void setFadeIn(Duration duration, double volume);

		void setFadeOut(Duration duration) const;

		void setFadeOut(Duration duration, double volume);

		bool isPlaying() const;

		bool isFading() const;

		double volume() const;

		void setVolume(double volume);

		bool muted() const;

		void setMuted(bool muted);

		std::size_t sampleRate() const;

		std::size_t numChannels() const;

		Duration latency() const;

		void lockBegin() const;

		void lockEnd() const;

		DWORD getData(void* buffer, DWORD length);
	};
}
