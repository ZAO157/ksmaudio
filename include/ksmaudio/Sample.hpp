#pragma once
#include <string>
#include <memory>
#include <vector>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include "ksmaudio/Backend.hpp"

namespace ksmaudio
{
	class Sample
	{
	private:
#ifdef KSMAUDIO_BACKEND_BASS
		HSAMPLE m_hSample = 0;
		std::string m_filePath;
		DWORD m_maxPolyphony = 1;
		bool m_restoreValid = false;
		void registerResource();
		void releaseNative();
		void rebuildNative();
		mutable std::vector<HSTREAM> m_asioChannels;
		mutable std::size_t m_nextAsioChannel = 0;
		int m_fastSlot = -1; // fast samples (FastSamplesActive()): slot in the device-mix voice mixer
		void registerFast();
		// static constexpr double kSampleGain = 1.333;   // about +2.5 dB on FX chip and laser slam sounds
#else
		class Impl;
		std::unique_ptr<Impl> m_impl;
#endif

	public:
		// Note: filePath must be in UTF-8
		Sample(const std::string& filePath, DWORD maxPolyphony = 1U);

		~Sample();

		Sample(const Sample&) = delete;

		Sample& operator=(const Sample&) = delete;

		Sample(Sample&& other) noexcept;

		Sample& operator=(Sample&& other) noexcept;

		void play(double volume = 1.0) const;
		bool schedulePlay(std::uint64_t outputFrame, double volume = 1.0) const;
		// Heard at audibleTime (fast samples); without them, plays now
		bool playAt(std::chrono::steady_clock::time_point audibleTime, double volume = 1.0) const;
		void cancelScheduled() const;
		void stop() const;
	};
}
