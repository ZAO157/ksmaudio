#include "ksmaudio/Stream.hpp"
#include <filesystem>
#include <fstream>
#include <optional>
#include "ksmaudio/ksmaudio.hpp"

namespace
{
	std::filesystem::path U8Path(const std::string& utf8Str)
	{
		return std::filesystem::path(
			std::u8string_view(reinterpret_cast<const char8_t*>(utf8Str.data()), utf8Str.size()));
	}

	// コンプレッサーのパラメータ値
	// HSP版: https://github.com/kshootmania/ksm-v1/blob/461901f1e925cb8cb474fd02726084cfca9ec3d4/kshootmania.hsp#L792
	// (音割れ改善のためにHSP版から変更している)
	constexpr BASS_BFX_COMPRESSOR2 kCompressorFXParams
	{
		.fGain = 18.0f,
		.fThreshold = -24.0f,
		.fRatio = 5.0f,
		.fAttack = 1.0f, // ※ms単位(44サンプル)
		.fRelease = 20.0f, // ※ms単位(882サンプル)
		.lChannel = BASS_BFX_CHANALL,
	};

	// コンプレッサーの前段の音量変更のパラメータ値
	constexpr BASS_BFX_VOLUME kVolumeFXParams
	{
		.lChannel = BASS_BFX_CHANALL,
		.fVolume = 0.1f,
	};

	// 各エフェクトの優先順位
	constexpr int kCompressorFXPriority = 0;
	constexpr int kVolumeAmplifyFXPriority = 5;
	constexpr int kVolumeFXPriority = 10;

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

	void ProcessAudioEffect(HDSP handle, DWORD channel, void* buffer, DWORD length, void* user)
	{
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
		return latencySec;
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

		// コンプレッサーを適用
		if (enableCompressor)
		{
			const HFX hCompressorFX = BASS_ChannelSetFX(m_hStream, BASS_FX_BFX_COMPRESSOR2, kCompressorFXPriority);
			BASS_FXSetParameters(hCompressorFX, &kCompressorFXParams);

			const HFX hVolumeFX = BASS_ChannelSetFX(m_hStream, BASS_FX_BFX_VOLUME, kVolumeFXPriority);
			BASS_FXSetParameters(hVolumeFX, &kVolumeFXParams);
		}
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
		return SecondsF{ scaledTime / m_playbackSpeed };
	}

	void Stream::seekPosSec(SecondsF time) const
	{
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
