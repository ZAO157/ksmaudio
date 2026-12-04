#include "ksmaudio/StreamWithEffects.hpp"

namespace ksmaudio
{
	AudioEffect::AudioEffectBus* StreamWithEffects::emplaceAudioEffectBusImpl(bool isLaser)
	{
		// Note: It is intentional to return the internal raw pointer of unique_ptr here.
		//       Management of the returned pointer is the responsibility of the caller.
		return m_audioEffectBuses.emplace_back(std::make_unique<AudioEffect::AudioEffectBus>(isLaser, &m_stream)).get();
	}

	StreamWithEffects::StreamWithEffects(const std::string& filePath, double volume, bool enableCompressor, bool preload, double playbackSpeed, bool decode)
		: m_stream(filePath, volume, enableCompressor, preload, false, playbackSpeed, decode)
	{
	}

	StreamWithEffects::StreamWithEffects(StreamWithEffects&& other) noexcept
		: m_stream(std::move(other.m_stream)), m_audioEffectBuses(std::move(other.m_audioEffectBuses))
	{
		for (auto& bus : m_audioEffectBuses)
			bus->rebindStream(&m_stream);
	}
	StreamWithEffects& StreamWithEffects::operator=(StreamWithEffects&& other) noexcept
	{
		if (this == &other)
			return *this;
		m_audioEffectBuses.clear(); // Remove old registrations before replacing the stream.
		m_stream = std::move(other.m_stream);
		m_audioEffectBuses = std::move(other.m_audioEffectBuses);
		for (auto& bus : m_audioEffectBuses)
			bus->rebindStream(&m_stream);
		return *this;
	}

	void StreamWithEffects::play() const
	{
		m_stream.play();
	}

	void StreamWithEffects::pause() const
	{
		m_stream.pause();
	}

	void StreamWithEffects::stop() const
	{
		m_stream.stop();
	}

	void StreamWithEffects::updateManually() const
	{
		m_stream.updateManually();
	}

	SecondsF StreamWithEffects::posSec() const
	{
		return m_stream.posSec();
	}

	void StreamWithEffects::seekPosSec(SecondsF timeSec) const
	{
		m_stream.seekPosSec(timeSec);
	}

	Duration StreamWithEffects::duration() const
	{
		return m_stream.duration();
	}

	std::size_t StreamWithEffects::sampleRate() const
	{
		return m_stream.sampleRate();
	}

	std::size_t StreamWithEffects::numChannels() const
	{
		return m_stream.numChannels();
	}

	Duration StreamWithEffects::latency() const
	{
		return m_stream.latency();
	}

	void StreamWithEffects::setFadeOut(Duration duration) const
	{
		m_stream.setFadeOut(duration);
	}

	double StreamWithEffects::volume() const
	{
		return m_stream.volume();
	}

	void StreamWithEffects::setVolume(double volume)
	{
		m_stream.setVolume(volume);
	}

	bool StreamWithEffects::muted() const
	{
		return m_stream.muted();
	}

	void StreamWithEffects::setMuted(bool muted)
	{
		m_stream.setMuted(muted);
	}

	bool StreamWithEffects::isPlaying() const
	{
		return m_stream.isPlaying();
	}

	DWORD StreamWithEffects::getData(void* buffer, DWORD length)
	{
		return m_stream.getData(buffer, length);
	}

	AudioEffect::AudioEffectBus* StreamWithEffects::emplaceAudioEffectBusFX()
	{
		return emplaceAudioEffectBusImpl(false);
	}

	AudioEffect::AudioEffectBus* StreamWithEffects::emplaceAudioEffectBusLaser()
	{
		return emplaceAudioEffectBusImpl(true);
	}
}
