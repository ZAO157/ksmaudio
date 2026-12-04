#pragma once
#include <string>
#include <memory>
#include <chrono>
#include "ksmaudio/Backend.hpp"

namespace ksmaudio
{
	class Sample
	{
	private:
#ifdef KSMAUDIO_BACKEND_BASS
		HSAMPLE m_hSample = 0;
		DWORD m_maxPolyphony = 1;
		int m_fastSlot = -1; // fast samples (KSM_LAZER_FAST_SE): slot in the device-mix voice mixer, -1 = none
		void registerFast();
		void releaseFast();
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

		/// @brief Plays the sample so that it is heard at audibleTime (fast samples, ksmaudio::FastSamplesActive()).
		/// Without fast samples it plays now, like play(). Returns false if the event could not be queued.
		bool playAt(std::chrono::steady_clock::time_point audibleTime, double volume = 1.0) const;
	};
}
