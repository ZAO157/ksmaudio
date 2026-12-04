#include "ksmaudio/Diagnostics.hpp"
#include "ksmaudio/Sample.hpp"
#include "ksmaudio/ksmaudio.hpp"
#include "AsioOutput.hpp"
#include "OutputResources.hpp"
#include <stdexcept>
#include <cassert>
#include <filesystem>
#include <utility>
#include <vector>
#include <cstring>

namespace
{
	std::filesystem::path U8Path(const std::string& utf8Str)
	{
		return std::filesystem::path(
			std::u8string_view(reinterpret_cast<const char8_t*>(utf8Str.data()), utf8Str.size()));
	}

	HSAMPLE LoadSample(const std::string& filePath, DWORD maxPolyphony)
	{
		ksmaudio::qa::Scope qaLoad{ "BASS_SampleLoad", true };
		assert(1 <= maxPolyphony && maxPolyphony <= 65535);
		const auto fsPath = U8Path(filePath);
		return BASS_SampleLoad(FALSE, fsPath.c_str(), 0, 0, maxPolyphony, BASS_SAMPLE_OVER_POS | (ksmaudio::IsASIOActive() ? BASS_SAMPLE_FLOAT : 0));
	}
}

namespace ksmaudio
{
	// Fast samples: the sample's PCM, converted once to the mixer's rate and channels
	void Sample::registerFast()
	{
		auto& mixer = detail::FastMixer();
		if (!m_hSample || !mixer.running() || IsASIOActive())
			return;
		BASS_SAMPLE info{};
		if (!BASS_SampleGetInfo(m_hSample, &info) || info.chans == 0 || info.length == 0)
			return;
		std::vector<char> raw(info.length);
		if (!BASS_SampleGetData(m_hSample, raw.data()))
			return;
		const std::size_t bytesPerSample = (info.flags & BASS_SAMPLE_FLOAT) ? 4 : (info.flags & BASS_SAMPLE_8BITS) ? 1 : 2;
		const std::size_t frames = info.length / (bytesPerSample * info.chans);
		std::vector<float> pcm(frames * info.chans);
		for (std::size_t i = 0; i < pcm.size(); ++i)
		{
			if (bytesPerSample == 4)
				std::memcpy(&pcm[i], raw.data() + i * 4, 4);
			else if (bytesPerSample == 1)
				pcm[i] = (static_cast<unsigned char>(raw[i]) - 128) / 128.0f;
			else
			{
				std::int16_t v;
				std::memcpy(&v, raw.data() + i * 2, 2);
				pcm[i] = v / 32768.0f;
			}
		}
		const float volume = info.volume; // the sample's default volume (BASS applies it to each channel)
		for (float& v : pcm)
			v *= volume;
		m_fastSlot = mixer.registerSample(detail::MakeFastPcm(pcm.data(), frames, static_cast<int>(info.chans), info.freq, mixer.channels(), mixer.rate()),
										  static_cast<int>(m_maxPolyphony));
	}

	Sample::Sample(const std::string& filePath, DWORD maxPolyphony)
		: m_hSample(LoadSample(filePath, maxPolyphony)), m_filePath(filePath), m_maxPolyphony(maxPolyphony)
	{
		registerFast();
		if (IsASIOActive() && m_hSample)
		{
			for (DWORD i = 0; i < maxPolyphony; ++i)
			{
				const HSTREAM channel = BASS_SampleGetChannel(m_hSample, BASS_SAMCHAN_STREAM | BASS_STREAM_DECODE);
				if (!channel || !detail::AttachOutputChannel(channel))
				{
					if (channel)
						qa::Call("BASS_StreamFree.sampleVoice", channel, [&]
								 {
									 return BASS_StreamFree(channel);
								 },
								 []
								 {
									 return BASS_ErrorGetCode();
								 });
					for (const auto value : m_asioChannels)
						BASS_StreamFree(value);
					BASS_SampleFree(m_hSample);
					m_hSample = 0;
					throw std::runtime_error("Cannot attach effect sound to ASIO mixer");
				}
				m_asioChannels.push_back(channel);
			}
		}
		registerResource();
	}

	void Sample::registerResource()
	{
		detail::OutputResources()[this] = {
			[this]
			{
				if (m_hSample)
					m_restoreValid = true;
			},
			[this]
			{
				releaseNative();
			},
			[this]
			{
				rebuildNative();
			},
			[]
			{
			}
		};
	}
	void Sample::releaseNative()
	{
		ksmaudio::qa::Scope qaScope{ "Sample.releaseNative", true };
		OutputBatchLock callbackBoundary;
		const std::string_view file{ m_filePath };
		qa::Event("SAMPLE_RELEASE", m_hSample, 0, file.substr(file.find_last_of("/\\\\") + 1));
		cancelScheduled();
		for (auto channel : m_asioChannels)
		{
			detail::ForgetChannel(channel);
			qa::Call("BASS_StreamFree.sampleVoice", channel, [&]
					 {
						 return BASS_StreamFree(channel);
					 },
					 []
					 {
						 return BASS_ErrorGetCode();
					 });
		}
		m_asioChannels.clear();
		m_nextAsioChannel = 0;
		if (m_fastSlot >= 0)
			detail::FastMixer().releaseSample(std::exchange(m_fastSlot, -1));
		if (m_hSample)
		{
			const auto h = std::exchange(m_hSample, 0);
			qa::Call("BASS_SampleFree", h, [&]
					 {
						 return BASS_SampleFree(h);
					 },
					 []
					 {
						 return BASS_ErrorGetCode();
					 });
		}
	}
	void Sample::rebuildNative()
	{
		if (!m_restoreValid)
			return;
		Sample replacement(m_filePath, m_maxPolyphony);
		if (!replacement.m_hSample)
			throw std::runtime_error("Cannot reload effect sound: " + m_filePath);
		*this = std::move(replacement);
		m_restoreValid = true;
	}
	Sample::~Sample()
	{
		detail::OutputResources().erase(this);
		releaseNative();
	}

	Sample::Sample(Sample&& other) noexcept
	{
		*this = std::move(other);
	}

	Sample& Sample::operator=(Sample&& other) noexcept
	{
		if (this != &other)
		{
			releaseNative();
			other.cancelScheduled();
			detail::OutputResources().erase(&other);
			m_filePath = std::move(other.m_filePath);
			m_maxPolyphony = other.m_maxPolyphony;
			m_restoreValid = other.m_restoreValid;
			registerResource();
			m_hSample = std::exchange(other.m_hSample, 0);
			m_asioChannels = std::move(other.m_asioChannels);
			m_nextAsioChannel = other.m_nextAsioChannel;
			m_fastSlot = std::exchange(other.m_fastSlot, -1);
		}
		return *this;
	}

	bool Sample::schedulePlay(std::uint64_t outputFrame, double volume) const
	{
		return m_hSample && detail::ScheduleSample(this, outputFrame, volume);
	}
	void Sample::cancelScheduled() const
	{
		detail::CancelSample(this);
	}
	bool Sample::playAt(std::chrono::steady_clock::time_point audibleTime, double volume) const
	{
		if (m_fastSlot >= 0 && detail::FastMixer().running())
			return detail::FastMixer().playAt(m_fastSlot, static_cast<float>(volume), audibleTime);
		play(volume);
		return true;
	}
	void Sample::stop() const
	{
		OutputBatchLock boundary;
		cancelScheduled();
		if (m_fastSlot >= 0)
			detail::FastMixer().stopSample(m_fastSlot);
		if (!m_hSample)
			return;
		for (const auto channel : m_asioChannels)
			detail::PauseOutputChannel(channel);
		BASS_SampleStop(m_hSample);
	}
	void Sample::play(double volume) const
	{
		// volume *= kSampleGain;
		OutputBatchLock lock;
		if (m_hSample == 0)
		{
			return;
		}
		if (m_fastSlot >= 0 && detail::FastMixer().running())
		{
			detail::FastMixer().play(m_fastSlot, static_cast<float>(volume));
			return;
		}
		if (!m_asioChannels.empty())
		{
			const HSTREAM channel = m_asioChannels[m_nextAsioChannel];
			m_nextAsioChannel = (m_nextAsioChannel + 1) % m_asioChannels.size();
			detail::PauseOutputChannel(channel);
			BASS_ChannelSetAttribute(channel, BASS_ATTRIB_VOL, static_cast<float>(volume));
			detail::PlayOutputChannel(channel, true);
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
}
