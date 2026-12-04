#include "ksmaudio/Diagnostics.hpp"
#include "ksmaudio/Stream.hpp"
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include "ksmaudio/ksmaudio.hpp"
#include "AsioOutput.hpp"
#include "OutputResources.hpp"
#include <utility>
#include <cmath>
#include "ksmaudio/BgmCompressor.hpp"
#include "ksmaudio/DenormalGuard.hpp"
#include "LazerTiming.hpp" // KSM_LAZER_TIMING / KSM_LAZER_BUFFER (non-ASIO only)

// KSM_BGM_COMPRESSOR (default true): the music track compressor (BgmCompressor.hpp, Claude's model of Pro-C 3 with
// ZAO's settings, threshold 0 dBFS) at the end of the music stream, then the 0.8 trim. false: the trim only.
// Read only in this file (Stream.hpp has the same layout either way).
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

	constexpr float kMusicTrim = 0.8f;   // about -1.94 dB music trim to restore upstream's music/hitsound balance

	std::unique_ptr<std::vector<char>> Preload(const std::string& filePath)
	{
		ksmaudio::qa::Scope qaLoad{ "stream.file.preload", true };
		const std::string_view file{ filePath };
		ksmaudio::qa::Event("STREAM_LOAD", 0, 0, file.substr(file.find_last_of("/\\\\") + 1));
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
		ksmaudio::qa::Scope qaLoad{ "BASS_StreamCreateFile", true };
		const std::string_view file{ filePath };
		ksmaudio::qa::Event("STREAM_LOAD", 0, 0, file.substr(file.find_last_of("/\\\\") + 1));
		const DWORD loopFlag = loop ? BASS_SAMPLE_LOOP : 0;
		const DWORD decodeFlag = (forTempo || decode) ? BASS_STREAM_DECODE : 0;
		const DWORD floatFlag = (decode || ksmaudio::IsASIOActive()) ? BASS_SAMPLE_FLOAT : 0;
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
		ksmaudio::qa::Scope qaLoad{ "BASS_FX_TempoCreate", true };
		HSTREAM hTempoStream = BASS_FX_TempoCreate(hSourceStream, ksmaudio::IsASIOActive() ? (BASS_STREAM_DECODE | BASS_SAMPLE_FLOAT) : 0);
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
		ksmaudio::qa::Scope qaDSP{ "DSP.process" };
		const ksmaudio::detail::DenormalGuard denormalGuard; // no subnormal stalls in the effects' filters after silence
		const auto pAudioEffect = reinterpret_cast<ksmaudio::AudioEffect::IAudioEffect*>(user);
		const auto pData = reinterpret_cast<float*>(buffer);
		pAudioEffect->process(pData, length / sizeof(float));
	}

	double OutputDeviceLatencySec()
	{
		const double latencySec = []
		{
			BASS_INFO info{};
			if (BASS_GetInfo(&info))
			{
				return info.latency / 1000.0 + ksmaudio::detail::LimiterDelaySec();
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
		: m_preloadedBinary((preload || IsASIOActive()) ? Preload(filePath) : nullptr), m_hStreamSource(CreateSourceStream(m_preloadedBinary.get(), filePath, loop, playbackSpeed, decode || IsASIOActive())), m_hStream(CreateMainStream(m_hStreamSource, m_preloadedBinary.get(), filePath, loop, playbackSpeed, decode || IsASIOActive())), m_playbackSpeed(playbackSpeed), m_info(GetChannelInfo(m_hStream)), m_volume(volume), m_muted(false), m_decode(decode), m_filePath(filePath), m_compressor(enableCompressor), m_preload(preload), m_loop(loop)
	{
		if (IsASIOActive() && !decode && m_hStream && !detail::AttachOutputChannel(m_hStream))
		{
			BASS_StreamFree(m_hStream);
			m_hStream = 0;
			if (m_hStreamSource)
				qa::Call("BASS_StreamFree.source", *m_hStreamSource, [&]
						 {
							 return BASS_StreamFree(*m_hStreamSource);
						 },
						 []
						 {
							 return BASS_ErrorGetCode();
						 });
			throw std::runtime_error("Cannot attach audio stream to ASIO mixer");
		}
		registerResource();
		// 音量を設定
		applyVolume();

		// コンプレッサーを適用
		if (enableCompressor) {
			int trimPriority = kVolumeFXPriority;
			if constexpr (KSM_BGM_COMPRESSOR)
			{
				// BgmCompressor where the official compressor ran (after the effects and the volume FX), the trim after it
				if (m_info.freq > 0 && m_info.chans > 0)
				{
					m_bgmCompressor = std::make_unique<BgmCompressor>(static_cast<double>(m_info.freq), static_cast<std::size_t>(m_info.chans));
					if (BASS_ChannelSetDSP(m_hStream, ProcessBgmCompressor, m_bgmCompressor.get(), kCompressorFXPriority) != 0)
					{
						trimPriority = kCompressorFXPriority - 1;
					}
					else
					{
						m_bgmCompressor.reset();
					}
				}
			}
			const HFX hTrim = BASS_ChannelSetFX(m_hStream, BASS_FX_BFX_VOLUME, trimPriority);
			const BASS_BFX_VOLUME trim{ .lChannel = BASS_BFX_CHANALL, .fVolume = kMusicTrim };
			BASS_FXSetParameters(hTrim, &trim);
		}
		if constexpr (KSM_LAZER_TIMING)
		{
			if (!IsASIOActive() && !decode)
			{
				// short playback buffer (KSM_LAZER_MUSIC_BUFFER ms; 0 = unbuffered): effect changes are heard within it
				BASS_ChannelSetAttribute(m_hStream, BASS_ATTRIB_BUFFER, KSM_LAZER_MUSIC_BUFFER / 1000.0f);
			}
		}
	}

	void Stream::registerResource()
	{
		detail::OutputResources()[this] = {
			[this]
			{
				if (m_hStream)
				{
					m_restorePlaying = isPlaying();
					m_restoreValid = true;
					m_restorePosition = posSec();
				}
			},
			[this]
			{
				releaseNative();
			},
			[this]
			{
				rebuildNative();
			},
			[this]
			{
				if (m_hStream)
				{
					seekPosSec(m_restorePosition);
					if (m_restorePlaying)
						play();
				}
			}
		};
	}
	void Stream::releaseNative()
	{
		ksmaudio::qa::Scope qaScope{ "Stream.releaseNative", true };
		OutputBatchLock callbackBoundary;
		const std::string_view file{ m_filePath };
		qa::Event("STREAM_RELEASE", m_hStream, 0, file.substr(file.find_last_of("/\\\\") + 1));
		if (m_hStream)
		{
			detail::ForgetChannel(m_hStream);
			const auto handle = std::exchange(m_hStream, 0);
			qa::Call("BASS_StreamFree", handle, [&]
					 {
						 return BASS_StreamFree(handle);
					 },
					 []
					 {
						 return BASS_ErrorGetCode();
					 });
		}
		if (m_hStreamSource)
			qa::Call("BASS_StreamFree.source", *m_hStreamSource, [&]
					 {
						 return BASS_StreamFree(*m_hStreamSource);
					 },
					 []
					 {
						 return BASS_ErrorGetCode();
					 });
		m_hStreamSource.reset();
		m_hVolumeAmplifyFX = 0;
	}
	void Stream::rebuildNative()
	{
		if (!m_restoreValid)
			return;
		const auto effects = m_effects;
		const auto nextEffect = m_nextEffect;
		const bool playing = m_restorePlaying, muted = m_muted;
		const auto position = m_restorePosition;
		Stream replacement(m_filePath, m_volume, m_compressor, m_preload, m_loop, m_playbackSpeed, m_decode);
		if (!replacement.m_hStream)
			throw std::runtime_error("Cannot reload audio stream: " + m_filePath);
		*this = std::move(replacement);
		m_restoreValid = true;
		m_restorePlaying = playing;
		m_restorePosition = position;
		m_effects = effects;
		m_nextEffect = nextEffect;
		for (auto& [id, effect] : m_effects)
		{
			effect.native = BASS_ChannelSetDSP(m_hStream, ProcessAudioEffect, effect.effect, effect.priority);
			if (!effect.native)
				throw std::runtime_error("Cannot rebind audio DSP");
		}
		setMuted(muted);
	}
	Stream::~Stream()
	{
		detail::OutputResources().erase(this);
		releaseNative();
	}
	Stream::Stream(Stream&& other) noexcept
	{
		*this = std::move(other);
	}
	Stream& Stream::operator=(Stream&& other) noexcept
	{
		if (this == &other)
			return *this;
		releaseNative();
		detail::OutputResources().erase(&other);
		m_preloadedBinary = std::move(other.m_preloadedBinary);
		m_hStreamSource = std::exchange(other.m_hStreamSource, std::nullopt);
		m_hStream = std::exchange(other.m_hStream, 0);
		m_filePath = std::move(other.m_filePath);
		m_compressor = other.m_compressor;
		m_preload = other.m_preload;
		m_loop = other.m_loop;
		m_playbackSpeed = other.m_playbackSpeed;
		m_info = other.m_info;
		m_volume = other.m_volume;
		m_muted = other.m_muted;
		m_decode = other.m_decode;
		m_hVolumeAmplifyFX = std::exchange(other.m_hVolumeAmplifyFX, 0);
		m_bgmCompressor = std::move(other.m_bgmCompressor); // heap object: the DSP's user pointer stays valid
		m_clockRawSec = -1.0;
		m_effects = std::move(other.m_effects);
		m_nextEffect = other.m_nextEffect;
		m_restorePlaying = other.m_restorePlaying;
		m_restoreValid = other.m_restoreValid;
		m_restorePosition = other.m_restorePosition;
		m_generation = other.m_generation + 1;
		registerResource();
		return *this;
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
		++m_generation;
		detail::PlayOutputChannel(m_hStream);
	}

	void Stream::pause() const
	{
		++m_generation;
		detail::PauseOutputChannel(m_hStream);
	}

	void Stream::stop() const
	{
		ksmaudio::qa::Scope qaScope{ "Stream.stop", true };
		++m_generation;
		detail::StopOutputChannel(m_hStream);
	}

	void Stream::updateManually() const
	{
		if (!IsASIOActive())
			BASS_ChannelUpdate(m_hStream, 0);
	}

	SecondsF Stream::posSec() const
	{
		if (m_playbackSpeed == 0.0)
		{
			return SecondsF{ 0.0 };
		}
		const double scaledTime = BASS_ChannelBytes2Seconds(m_hStream, detail::OutputChannelGetPosition(m_hStream));
		const double raw = scaledTime / m_playbackSpeed;
		if constexpr (KSM_LAZER_TIMING)
		{
			if (!IsASIOActive()) // ASIO has its own clock (KSM_ASIO_AUDIBLE_BLOCK_FIX, BGM::update)
			{
				// Interpolated clock (like osu!framework's InterpolatingFramedClock): between BASS's position steps the
				// clock runs on the wall clock, pulled toward the reported position with an 80 ms half-life, snaps if
				// it is off by more than 40 ms, and never runs backward.
				const auto now = std::chrono::steady_clock::now();
				if (!isPlaying() || m_clockRawSec < 0.0)
				{
					m_clockSec = raw;
				}
				else
				{
					const double dt = std::chrono::duration<double>(now - m_clockWall).count();
					double t = m_clockSec + dt;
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
		}
		return SecondsF{ raw };
	}

	void Stream::seekPosSec(SecondsF time) const
	{
		++m_generation;
		m_clockRawSec = -1.0; // the interpolated clock restarts from the new position
		const double scaledTime = time.count() * m_playbackSpeed;
		detail::OutputChannelSetPosition(m_hStream, BASS_ChannelSeconds2Bytes(m_hStream, scaledTime));
	}

	AudioClockSnapshot Stream::clockSnapshot() const
	{
		ksmaudio::qa::Scope qaScope{ "Stream.clockSnapshot", false };
		OutputBatchLock lock;
		AudioClockSnapshot value;
		value.playing = isPlaying();
		value.generation = (detail::OutputGeneration() << 32) + m_generation;
		if (!m_hStream || m_playbackSpeed <= 0)
			return value;
		const QWORD rendered = detail::OutputChannelGetRenderPosition(m_hStream);
		const QWORD audible = detail::OutputChannelGetPosition(m_hStream);
		if (rendered == static_cast<QWORD>(-1) || audible == static_cast<QWORD>(-1))
			return value;
		value.outputFrame = detail::OutputFrame();
		value.valid = true;
		value.sinceCallbackSec = IsASIOActive() ? detail::SecondsSinceOutputCallback() : 0.0;
		value.audiblePositionSec = BASS_ChannelBytes2Seconds(m_hStream, audible) / m_playbackSpeed;
		value.renderPositionSec = IsASIOActive() ? BASS_ChannelBytes2Seconds(m_hStream, rendered) / m_playbackSpeed : value.audiblePositionSec;
		return value;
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
		OutputBatchLock callbackBoundary;
		const HDSP native = BASS_ChannelSetDSP(m_hStream, ProcessAudioEffect, pAudioEffect, priority);
		if (!native)
			return 0;
		const HDSP id = m_nextEffect++;
		m_effects.emplace(id, EffectRegistration{ pAudioEffect, priority, native });
		return id;
	}

	void Stream::removeAudioEffect(HDSP hDSP) const
	{
		ksmaudio::qa::Scope qaScope{ "Stream.removeAudioEffect", true };
		OutputBatchLock callbackBoundary;
		const auto it = m_effects.find(hDSP);
		if (it == m_effects.end())
			return;
		qa::Call("BASS_ChannelRemoveDSP", m_hStream, [&]
				 {
					 return BASS_ChannelRemoveDSP(m_hStream, it->second.native);
				 },
				 []
				 {
					 return BASS_ErrorGetCode();
				 });
		m_effects.erase(it);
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
		const DWORD status = detail::OutputChannelIsActive(m_hStream);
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
		if (IsASIOActive())
			return SecondsF{ GetAudioOutputStatus().latencySec };
		DWORD playbuf = BASS_ChannelGetData(m_hStream, NULL, BASS_DATA_AVAILABLE);
		if (playbuf != (DWORD)-1)
		{
			return SecondsF{ BASS_ChannelBytes2Seconds(m_hStream, playbuf) + OutputDeviceLatencySec() };
		}
		return SecondsF{ OutputDeviceLatencySec() };
	}

	void Stream::lockBegin() const
	{
		ksmaudio::qa::Scope qaScope{ "Stream.wait_lockBegin", false };
		// Match callback lock order: output boundary, then source. Preview/FX callers
		// can seek/play inside this lock without inverting the ASIO lock hierarchy.
		if (IsASIOActive())
			detail::LockOutput();
		qa::Scope channelLock{ "BASS_ChannelLock.wait" };
		BASS_ChannelLock(m_hStream, TRUE);
	}

	void Stream::lockEnd() const
	{
		BASS_ChannelLock(m_hStream, FALSE);
		if (IsASIOActive())
			detail::UnlockOutput();
	}

	DWORD Stream::getData(void* buffer, DWORD length)
	{
		return detail::OutputChannelGetData(m_hStream, buffer, length);
	}
}
