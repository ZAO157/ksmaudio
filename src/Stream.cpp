#include "ksmaudio/Stream.hpp"
#include <filesystem>
#include <fstream>
#include <optional>
#include "ksmaudio/ksmaudio.hpp"
#include "ksmaudio/BgmCompressor.hpp"
#include "ksmaudio/DenormalGuard.hpp"

// KSM_BGM_COMPRESSOR (default true): the music track compressor (BgmCompressor.hpp, Claude's model of Pro-C 3 with
// ZAO's settings, threshold 0 dBFS) at the end of the music stream, then the 0.8 trim. false: the trim only.
// Read only in this file (Stream.hpp has the same layout either way).
#include "LazerTiming.hpp" // KSM_LAZER_TIMING / KSM_LAZER_BUFFER

#ifndef KSM_BGM_COMPRESSOR
#define KSM_BGM_COMPRESSOR true
#endif

namespace
{
	std::filesystem::path U8Path(const std::string& utf8Str)
	{
		return std::filesystem::path(
			std::u8string_view(reinterpret_cast<const char8_t*>(utf8Str.data()), utf8Str.size()));
	}

	// The official BASS_FX compressor (pre-volume 0.1, threshold -24 dB, ratio 5, attack 1 ms, release 20 ms, gain
	// +18 dB; HSP version: kshootmania.hsp#L792) is replaced by BgmCompressor (KSM_BGM_COMPRESSOR) and the music trim.

	// 各エフェクトの優先順位
	constexpr int kCompressorFXPriority = 0;
	constexpr int kVolumeAmplifyFXPriority = 5;
	constexpr int kVolumeFXPriority = 10;

	// BgmCompressor runs where the official compressor ran (after the effects and the volume FX), the trim after it
	constexpr int kBgmCompressorPriority = kCompressorFXPriority;
	constexpr int kTrimAfterCompressorPriority = kCompressorFXPriority - 1;

	// Music trim used instead of the compressor: about -1.94 dB, close to the compressor path's
	// net gain on quiet passages (-20 dB + 18 dB), which keeps the music/hitsound balance.
	constexpr float kMusicTrim = 0.8f;

	std::unique_ptr<std::vector<char>> Preload(const std::string& filePath)
	{
		std::ifstream ifs(U8Path(filePath), std::ios::in | std::ios::binary);
		if (!ifs)
		{
			return nullptr;
		}
		ifs.seekg(0, std::ios::end);
		const std::size_t fileSize = static_cast<std::size_t>(ifs.tellg());
		auto binary = std::make_unique<std::vector<char>>(fileSize);
		ifs.seekg(0, std::ios::beg);
		ifs.read(binary->data(), fileSize);
		return binary;
	}

	HSTREAM LoadStream(const std::string& filePath, const std::vector<char>* pPreloadedBinary, bool loop, bool forTempo, bool decode)
	{
		const DWORD loopFlag = loop ? BASS_SAMPLE_LOOP : 0;
		const DWORD decodeFlag = (forTempo || decode) ? BASS_STREAM_DECODE : 0;
		const DWORD floatFlag = decode ? BASS_SAMPLE_FLOAT : 0;
		if (pPreloadedBinary == nullptr)
		{
			const auto fsPath = U8Path(filePath);
			return BASS_StreamCreateFile(FALSE, fsPath.c_str(), 0, 0, BASS_STREAM_PRESCAN | loopFlag | decodeFlag | floatFlag);
		}
		else
		{
			return BASS_StreamCreateFile(TRUE, pPreloadedBinary->data(), 0, static_cast<QWORD>(pPreloadedBinary->size()), BASS_STREAM_PRESCAN | loopFlag | decodeFlag | floatFlag);
		}
	}

	HSTREAM CreateTempoStream(HSTREAM hSourceStream, double playbackSpeed)
	{
		HSTREAM hTempoStream = BASS_FX_TempoCreate(hSourceStream, 0);
		const double tempo = (playbackSpeed - 1.0) * 100.0;
		BASS_ChannelSetAttribute(hTempoStream, BASS_ATTRIB_TEMPO, static_cast<float>(tempo));
		return hTempoStream;
	}

	BASS_CHANNELINFO GetChannelInfo(HSTREAM hStream)
	{
		// 読み込み失敗時にチャンネル数が0になるよう{}で明示的にゼロ初期化が必要
		BASS_CHANNELINFO info{};
		BASS_ChannelGetInfo(hStream, &info);
		return info;
	}

	void CALLBACK ProcessBgmCompressor(HDSP, DWORD, void* buffer, DWORD length, void* user)
	{
		const ksmaudio::detail::DenormalGuard denormalGuard;
		auto* pCompressor = static_cast<ksmaudio::BgmCompressor*>(user);
		pCompressor->process(static_cast<float*>(buffer), length / sizeof(float) / pCompressor->numChannels());
	}

	void ProcessAudioEffect(HDSP handle, DWORD channel, void* buffer, DWORD length, void* user)
	{
		const ksmaudio::detail::DenormalGuard denormalGuard; // no subnormal stalls in the effects' filters after silence
		const auto pAudioEffect = reinterpret_cast<ksmaudio::AudioEffect::IAudioEffect*>(user);
		const auto pData = reinterpret_cast<float*>(buffer);
		pAudioEffect->process(pData, length / sizeof(float));
	}

	double OutputDeviceLatencySec()
	{
		static const double latencySec = [] {
			BASS_INFO info{};
			if (BASS_GetInfo(&info))
			{
				return info.latency / 1000.0;
			}
			return 0.0;
		}();
		return latencySec + ksmaudio::MasterLimiterDelaySec(); // the master limiter delays everything by its lookahead
	}
}

namespace ksmaudio
{
	namespace
	{
		std::optional<HSTREAM> CreateSourceStream(const std::vector<char>* pPreloadedBinary, const std::string& filePath, bool loop, double playbackSpeed, bool decode)
		{
			if (playbackSpeed != 1.0)
			{
				return LoadStream(filePath, pPreloadedBinary, loop, true, decode);
			}
			return std::nullopt;
		}

		HSTREAM CreateMainStream(std::optional<HSTREAM> hStreamSource, const std::vector<char>* pPreloadedBinary, const std::string& filePath, bool loop, double playbackSpeed, bool decode)
		{
			if (hStreamSource.has_value())
			{
				return CreateTempoStream(hStreamSource.value(), playbackSpeed);
			}
			return LoadStream(filePath, pPreloadedBinary, loop, false, decode);
		}
	}

	Stream::Stream(const std::string& filePath, double volume, bool enableCompressor, bool preload, bool loop, double playbackSpeed, bool decode)
		: m_preloadedBinary(preload ? Preload(filePath) : nullptr)
		, m_hStreamSource(CreateSourceStream(m_preloadedBinary.get(), filePath, loop, playbackSpeed, decode))
		, m_hStream(CreateMainStream(m_hStreamSource, m_preloadedBinary.get(), filePath, loop, playbackSpeed, decode))
		, m_playbackSpeed(playbackSpeed)
		, m_info(GetChannelInfo(m_hStream))
		, m_volume(volume)
		, m_muted(false)
		, m_decode(decode)
	{
		// 音量を設定
		applyVolume();

		if constexpr (KSM_LAZER_TIMING)
		{
			if (!decode)
			{
				// short playback buffer (KSM_LAZER_MUSIC_BUFFER ms; 0 = unbuffered, osu!framework's choice, which renders the
				// music and its effects inside the device thread): effect changes are heard within the buffer
				BASS_ChannelSetAttribute(m_hStream, BASS_ATTRIB_BUFFER, KSM_LAZER_MUSIC_BUFFER / 1000.0f);
			}
		}

		// コンプレッサーを適用
		if (enableCompressor)
		{
			int trimPriority = kVolumeFXPriority;
			if constexpr (KSM_BGM_COMPRESSOR)
			{
				if (m_info.freq > 0 && m_info.chans > 0)
				{
					m_compressor = std::make_unique<BgmCompressor>(static_cast<double>(m_info.freq), static_cast<std::size_t>(m_info.chans));
					if (BASS_ChannelSetDSP(m_hStream, ProcessBgmCompressor, m_compressor.get(), kBgmCompressorPriority) != 0)
					{
						trimPriority = kTrimAfterCompressorPriority;
					}
					else
					{
						m_compressor.reset();
					}
				}
			}
			// music trim (after the compressor if there is one); peaks are handled by the master limiter
			const HFX hTrimFX = BASS_ChannelSetFX(m_hStream, BASS_FX_BFX_VOLUME, trimPriority);
			const BASS_BFX_VOLUME trim{ .lChannel = BASS_BFX_CHANALL, .fVolume = kMusicTrim };
			BASS_FXSetParameters(hTrimFX, &trim);
		}

		// re-attach the master limiter if the device mix stream was freed (output format change)
		EnsureMasterLimiter();
	}

	Stream::~Stream()
	{
		BASS_StreamFree(m_hStream);
		if (m_hStreamSource.has_value())
		{
			BASS_StreamFree(m_hStreamSource.value());
		}
	}

	void Stream::applyVolume()
	{
		if (m_decode)
		{
			// decodeモードではBASS_ATTRIB_VOLが効かないため、BASS_FX_BFX_VOLUMEで制御
			if (m_hVolumeAmplifyFX == 0)
			{
				m_hVolumeAmplifyFX = BASS_ChannelSetFX(m_hStream, BASS_FX_BFX_VOLUME, kVolumeAmplifyFXPriority);
			}
			const BASS_BFX_VOLUME params{ .lChannel = BASS_BFX_CHANALL, .fVolume = static_cast<float>(m_volume) };
			BASS_FXSetParameters(m_hVolumeAmplifyFX, &params);
		}
		else if (m_volume > 1.0)
		{
			// 100%超の場合はBASS_FX_BFX_VOLUMEエフェクトで増幅
			if (m_hVolumeAmplifyFX == 0)
			{
				m_hVolumeAmplifyFX = BASS_ChannelSetFX(m_hStream, BASS_FX_BFX_VOLUME, kVolumeAmplifyFXPriority);
			}
			const BASS_BFX_VOLUME params{ .lChannel = BASS_BFX_CHANALL, .fVolume = static_cast<float>(m_volume) };
			BASS_FXSetParameters(m_hVolumeAmplifyFX, &params);
			BASS_ChannelSetAttribute(m_hStream, BASS_ATTRIB_VOL, 1.0f);
		}
		else
		{
			// 100%以下の場合はBASS_ATTRIB_VOLを使用
			if (m_hVolumeAmplifyFX != 0)
			{
				// エフェクトを無効化
				const BASS_BFX_VOLUME params{ .lChannel = BASS_BFX_CHANALL, .fVolume = 1.0f };
				BASS_FXSetParameters(m_hVolumeAmplifyFX, &params);
			}
			BASS_ChannelSetAttribute(m_hStream, BASS_ATTRIB_VOL, static_cast<float>(m_volume));
		}
	}

	void Stream::play() const
	{
		BASS_ChannelPlay(m_hStream, FALSE);
	}

	void Stream::pause() const
	{
		BASS_ChannelPause(m_hStream);
	}

	void Stream::stop() const
	{
		BASS_ChannelStop(m_hStream);
	}

	void Stream::updateManually() const
	{
		BASS_ChannelUpdate(m_hStream, 0);
	}

	SecondsF Stream::posSec() const
	{
		if (m_playbackSpeed == 0.0)
		{
			return SecondsF{ 0.0 };
		}
		const double scaledTime = BASS_ChannelBytes2Seconds(m_hStream, BASS_ChannelGetPosition(m_hStream, BASS_POS_BYTE));
		const double raw = scaledTime / m_playbackSpeed;
		if constexpr (KSM_LAZER_TIMING)
		{
			// Interpolated clock (like osu!framework's InterpolatingFramedClock): the position BASS reports moves in
			// device-update steps; between them the clock runs on the wall clock and is pulled toward the reported
			// position with an 80 ms half-life, snaps if it is off by more than 40 ms, and never runs backward.
			const auto now = std::chrono::steady_clock::now();
			if (!isPlaying() || m_clockRawSec < 0.0)
			{
				m_clockSec = raw;
			}
			else
			{
				const double dt = std::chrono::duration<double>(now - m_clockWall).count();
				double t = m_clockSec + dt; // the wall clock in song time (posSec is already divided by the speed)
				if (std::abs(t - raw) > 0.040)
				{
					t = raw;
				}
				else
				{
					t += (raw - t) * (1.0 - std::exp2(-dt / 0.080));
				}
				m_clockSec = (std::max)(t, m_clockSec);
			}
			m_clockRawSec = raw;
			m_clockWall = now;
			return SecondsF{ m_clockSec };
		}
		return SecondsF{ raw };
	}

	void Stream::seekPosSec(SecondsF time) const
	{
		m_clockRawSec = -1.0; // the interpolated clock restarts from the new position
		const double scaledTime = time.count() * m_playbackSpeed;
		BASS_ChannelSetPosition(m_hStream, BASS_ChannelSeconds2Bytes(m_hStream, scaledTime), BASS_POS_BYTE);
	}

	Duration Stream::duration() const
	{
		if (m_playbackSpeed == 0.0)
		{
			return Duration{ 0.0 };
		}
		const double scaledDuration = BASS_ChannelBytes2Seconds(m_hStream, BASS_ChannelGetLength(m_hStream, BASS_POS_BYTE));
		return Duration{ scaledDuration / m_playbackSpeed };
	}

	HDSP Stream::addAudioEffect(AudioEffect::IAudioEffect* pAudioEffect, int priority) const
	{
		return BASS_ChannelSetDSP(m_hStream, ProcessAudioEffect, pAudioEffect, priority);
	}

	void Stream::removeAudioEffect(HDSP hDSP) const
	{
		BASS_ChannelRemoveDSP(m_hStream, hDSP);
	}

	void Stream::setFadeIn(Duration duration) const
	{
		// 音量を0から本来の音量まで推移させる(100%超の増幅はBASS_FX_BFX_VOLUME側で行うため上限は1.0)
		const float targetVolume = m_volume > 1.0 ? 1.0f : static_cast<float>(m_volume);
		BASS_ChannelSetAttribute(m_hStream, BASS_ATTRIB_VOL, 0.0f);
		BASS_ChannelSlideAttribute(m_hStream, BASS_ATTRIB_VOL, targetVolume, static_cast<DWORD>(duration.count() * 1000));
	}

	void Stream::setFadeIn(Duration duration, double volume)
	{
		m_volume = volume;
		applyVolume();
		setFadeIn(duration);
	}

	void Stream::setFadeOut(Duration duration) const
	{
		// 音量を現在値から0まで推移させる(1.0へリセットするとフェード開始時に音量が跳ね上がるため)
		BASS_ChannelSlideAttribute(m_hStream, BASS_ATTRIB_VOL, 0.0f, static_cast<DWORD>(duration.count() * 1000));
	}

	void Stream::setFadeOut(Duration duration, double volume)
	{
		m_volume = volume;
		applyVolume();
		setFadeOut(duration);
	}
	
	bool Stream::isPlaying() const
	{
		const DWORD status = BASS_ChannelIsActive(m_hStream);
		return status == BASS_ACTIVE_PLAYING || status == BASS_ACTIVE_STALLED;
	}

	bool Stream::isFading() const
	{
		return BASS_ChannelIsSliding(m_hStream, BASS_ATTRIB_VOL);
	}

	void Stream::setVolume(double volume)
	{
		m_volume = volume;
		if (!m_muted)
		{
			applyVolume();
		}
	}

	double Stream::volume() const
	{
		return m_volume;
	}

	bool Stream::muted() const
	{
		return m_muted;
	}

	void Stream::setMuted(bool muted)
	{
		m_muted = muted;
		if (m_decode)
		{
			// decodeモードではBASS_ATTRIB_VOLが効かないため、BASS_FX_BFX_VOLUMEで制御
			if (m_hVolumeAmplifyFX == 0)
			{
				m_hVolumeAmplifyFX = BASS_ChannelSetFX(m_hStream, BASS_FX_BFX_VOLUME, kVolumeAmplifyFXPriority);
			}
			const float vol = muted ? 0.0f : static_cast<float>(m_volume);
			const BASS_BFX_VOLUME params{ .lChannel = BASS_BFX_CHANALL, .fVolume = vol };
			BASS_FXSetParameters(m_hVolumeAmplifyFX, &params);
		}
		else if (muted)
		{
			BASS_ChannelSetAttribute(m_hStream, BASS_ATTRIB_VOL, 0.0f);
		}
		else
		{
			// ミュート中に変更された音量を反映
			applyVolume();
		}
	}

	std::size_t Stream::sampleRate() const
	{
		return static_cast<std::size_t>(m_info.freq);
	}

	std::size_t Stream::numChannels() const
	{
		return static_cast<std::size_t>(m_info.chans);
	}

	SecondsF Stream::latency() const
	{
		DWORD playbuf = BASS_ChannelGetData(m_hStream, NULL, BASS_DATA_AVAILABLE);
		if (playbuf != (DWORD)-1)
		{
			return SecondsF{ BASS_ChannelBytes2Seconds(m_hStream, playbuf) + OutputDeviceLatencySec() };
		}
		return SecondsF{ OutputDeviceLatencySec() };
	}

	void Stream::lockBegin() const
	{
		BASS_ChannelLock(m_hStream, TRUE);
	}

	void Stream::lockEnd() const
	{
		BASS_ChannelLock(m_hStream, FALSE);
	}

	DWORD Stream::getData(void* buffer, DWORD length)
	{
		return BASS_ChannelGetData(m_hStream, buffer, length);
	}
}
