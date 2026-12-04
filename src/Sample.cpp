#include "ksmaudio/Sample.hpp"
#include "FastSamples.hpp"
#include <cassert>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <utility>
#include <vector>

namespace
{
	std::filesystem::path U8Path(const std::string& utf8Str)
	{
		return std::filesystem::path(
			std::u8string_view(reinterpret_cast<const char8_t*>(utf8Str.data()), utf8Str.size()));
	}

	HSAMPLE LoadSample(const std::string& filePath, DWORD maxPolyphony)
	{
		assert(1 <= maxPolyphony && maxPolyphony <= 65535);
		const auto fsPath = U8Path(filePath);
		return BASS_SampleLoad(FALSE, fsPath.c_str(), 0, 0, maxPolyphony, BASS_SAMPLE_OVER_POS);
	}
}

namespace ksmaudio
{
	Sample::Sample(const std::string& filePath, DWORD maxPolyphony)
		: m_hSample(LoadSample(filePath, maxPolyphony))
		, m_maxPolyphony(maxPolyphony)
	{
		registerFast();
	}

	// Fast samples: the sample's PCM, converted once to the mixer's rate and channel count.
	// Only while the mixer runs (KSM_LAZER_FAST_SE and the device mix available); otherwise the sample stays on BASS.
	void Sample::registerFast()
	{
		auto& mixer = detail::FastMixer();
		if (m_hSample == 0 || !mixer.running())
		{
			return;
		}
		BASS_SAMPLE info{};
		if (!BASS_SampleGetInfo(m_hSample, &info) || info.chans == 0 || info.length == 0)
		{
			return;
		}
		std::vector<char> raw(info.length);
		if (!BASS_SampleGetData(m_hSample, raw.data()))
		{
			return;
		}
		const std::size_t bytesPerSample = (info.flags & BASS_SAMPLE_FLOAT) ? 4 : (info.flags & BASS_SAMPLE_8BITS) ? 1 : 2;
		const std::size_t frames = info.length / (bytesPerSample * info.chans);
		std::vector<float> pcm(frames * info.chans);
		for (std::size_t i = 0; i < pcm.size(); ++i)
		{
			if (bytesPerSample == 4)
			{
				std::memcpy(&pcm[i], raw.data() + i * 4, 4);
			}
			else if (bytesPerSample == 1)
			{
				pcm[i] = (static_cast<unsigned char>(raw[i]) - 128) / 128.0f;
			}
			else
			{
				std::int16_t v;
				std::memcpy(&v, raw.data() + i * 2, 2);
				pcm[i] = v / 32768.0f;
			}
		}
		const float volume = info.volume; // the sample's default volume (BASS applies it to each channel)
		for (float& v : pcm)
		{
			v *= volume;
		}
		m_fastSlot = mixer.registerSample(
			detail::MakeFastPcm(pcm.data(), frames, static_cast<int>(info.chans), info.freq, mixer.channels(), mixer.rate()),
			static_cast<int>(m_maxPolyphony));
	}

	void Sample::releaseFast()
	{
		if (m_fastSlot >= 0)
		{
			detail::FastMixer().releaseSample(std::exchange(m_fastSlot, -1));
		}
	}

	Sample::~Sample()
	{
		releaseFast();
		if (m_hSample != 0)
		{
			BASS_SampleFree(m_hSample);
		}
	}

	Sample::Sample(Sample&& other) noexcept
		: m_hSample(std::exchange(other.m_hSample, 0))
		, m_maxPolyphony(other.m_maxPolyphony)
		, m_fastSlot(std::exchange(other.m_fastSlot, -1))
	{
	}

	Sample& Sample::operator=(Sample&& other) noexcept
	{
		if (this != &other)
		{
			releaseFast();
			if (m_hSample != 0)
			{
				BASS_SampleFree(m_hSample);
			}
			m_hSample = std::exchange(other.m_hSample, 0);
			m_maxPolyphony = other.m_maxPolyphony;
			m_fastSlot = std::exchange(other.m_fastSlot, -1);
		}
		return *this;
	}

	void Sample::play(double volume) const
	{
		if (m_hSample == 0)
		{
			return;
		}
		if (m_fastSlot >= 0 && detail::FastMixer().running())
		{
			detail::FastMixer().play(m_fastSlot, static_cast<float>(volume));
			return;
		}
		const HCHANNEL hChannel = BASS_SampleGetChannel(m_hSample, FALSE);
		if (hChannel == 0)
		{
			return;
		}
		BASS_ChannelSetAttribute(hChannel, BASS_ATTRIB_VOL, static_cast<float>(volume));
		BASS_ChannelPlay(hChannel, TRUE);
	}

	bool Sample::playAt(std::chrono::steady_clock::time_point audibleTime, double volume) const
	{
		if (m_hSample != 0 && m_fastSlot >= 0 && detail::FastMixer().running())
		{
			return detail::FastMixer().playAt(m_fastSlot, static_cast<float>(volume), audibleTime);
		}
		play(volume);
		return true;
	}
}
