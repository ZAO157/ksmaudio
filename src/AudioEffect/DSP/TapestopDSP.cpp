#include "ksmaudio/AudioEffect/DSP/TapestopDSP.hpp"
#include <cmath>

namespace ksmaudio::AudioEffect
{
	namespace
	{
		// 1フレームあたりの再生速度の減衰量
		// decay = 2.5^(-framesSinceTrigger / 8000 / sampleRateScale): kept as a running product (one
		// multiplication per frame instead of a pow)
		float SlowDownFactor(float speedParam, double decay)
		{
			const float scale = (std::max)(speedParam * 100, 0.0f) + 1.0f;
			const float rate = static_cast<float>(decay) + 0.5f;
			return scale * rate / 500000.0f;
		}

		// 再生速度をもとにフェードアウト用の振幅倍率を求める
		constexpr float FadeOutScale(float playSpeed)
		{
			if (0.0f <= playSpeed && playSpeed < 0.25f)
			{
				return playSpeed * 4.0f;
			}

			return 1.0f;
		}

		// ディレイタイムの最大秒数(リングバッファのサイズ)
		constexpr std::size_t kMaxDelayTimeSec = 10U;
	}

	namespace detail
	{
		float TapeStopSpeedController::nextSpeed(const TapestopDSPParams& params, float sampleRateScale)
		{
			if (params.trigger)
			{
				if (sampleRateScale != m_decayStepScale)
				{
					m_decayStep = std::pow(2.5, -1.0 / 8000.0 / static_cast<double>(sampleRateScale));
					m_decayStepScale = sampleRateScale;
				}
				m_currentPlaySpeed -= SlowDownFactor(params.speed, m_decay);
				m_decay *= m_decayStep;
				if (m_currentPlaySpeed < 0.0f)
				{
					m_currentPlaySpeed = 0.0f;
				}
				++m_framesSinceTrigger;
			}
			else
			{
				reset();
			}

			return m_currentPlaySpeed;
		}

		void TapeStopSpeedController::reset()
		{
			m_currentPlaySpeed = 1.0f;
			m_framesSinceTrigger = 0U;
			m_decay = 1.0;
		}
	}

	TapestopDSP::TapestopDSP(const DSPCommonInfo& info)
		: m_info(info)
		, m_timeModulator(kMaxDelayTimeSec * info.sampleRate * info.numChannels, info.numChannels)
	{
	}

	void TapestopDSP::process(float* pData, std::size_t dataSize, bool bypass, const TapestopDSPParams& params)
	{
		if (m_info.isUnsupported)
		{
			return;
		}

		assert(dataSize % m_info.numChannels == 0);
		
		if (!bypass && params.trigger)
		{
			const std::size_t frameSize = dataSize / m_info.numChannels;
			for (std::size_t i = 0U; i < frameSize; ++i)
			{
				const float playSpeed = m_speedController.nextSpeed(params, m_info.sampleRateScale);
				const float fadeOutScale = FadeOutScale(playSpeed);
				m_timeModulator.update(playSpeed);
				for (std::size_t ch = 0; ch < m_info.numChannels; ++ch)
				{
					const float wet = m_timeModulator.readWrite(*pData, ch) * fadeOutScale;
					*pData = std::lerp(*pData, wet, params.mix);
					++pData;
				}
				m_timeModulator.advanceCursor();
			}
		}
		else
		{
			m_timeModulator.writeAndAdvanceCursor(pData, dataSize);
		}
	}

	void TapestopDSP::updateParams(const TapestopDSPParams& params)
	{
		if (params.reset)
		{
			m_timeModulator.resetDelayTime();
			m_speedController.reset();
		}
	}
}
