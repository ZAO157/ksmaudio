#pragma once
#include "ksmaudio/AudioEffect/AudioEffect.hpp"
#include "ksmaudio/AudioEffect/Params/SidechainParams.hpp"

namespace ksmaudio::AudioEffect
{
	class SidechainDSP
	{
	private:
		const DSPCommonInfo m_info;
		std::size_t m_cursorFrames = 0U;
		std::size_t m_attackFrames = 0U;
		std::size_t m_holdFrames = 0U;
		std::size_t m_releaseFrames = 0U;
		std::ptrdiff_t m_framesUntilTrigger = -1;
		float m_gainDb = 0.0f;        // current gain (dB, <= 0)
		float m_attackStartDb = 0.0f; // gain when the last trigger came: the attack starts from here
		bool m_triggered = false;     // false until the first trigger (unity gain)

		float gainDb(float targetDb) const;

	public:
		explicit SidechainDSP(const DSPCommonInfo& info);

		void process(float* pData, std::size_t dataSize, bool bypass, const SidechainDSPParams& params);

		void updateParams(const SidechainDSPParams& params);

		void reset();
	};
}
