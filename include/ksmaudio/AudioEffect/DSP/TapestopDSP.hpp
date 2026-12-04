#pragma once
#include "ksmaudio/AudioEffect/AudioEffect.hpp"
#include "ksmaudio/AudioEffect/Params/TapestopParams.hpp"
#include "ksmaudio/AudioEffect/detail/TimeModulator.hpp"

namespace ksmaudio::AudioEffect
{
	namespace detail
	{
        class TapeStopSpeedController
        {
        private:
			std::size_t m_framesSinceTrigger = 0U;
			float m_currentPlaySpeed = 1.0f;
			double m_decay = 1.0;         // 2.5^(-framesSinceTrigger / 8000 / sampleRateScale)
			double m_decayStep = 0.0;     // its factor per frame
			float m_decayStepScale = 0.0f; // sampleRateScale m_decayStep was computed for

        public:
            float nextSpeed(const TapestopDSPParams& params, float sampleRateScale);

			void reset();
        };
	}

	class TapestopDSP
	{
	private:
		const DSPCommonInfo m_info;
		detail::TapeStopSpeedController m_speedController;
		detail::TimeModulator m_timeModulator;

	public:
		explicit TapestopDSP(const DSPCommonInfo& info);

		void process(float* pData, std::size_t dataSize, bool bypass, const TapestopDSPParams& params);

		void updateParams(const TapestopDSPParams& params);
	};
}
