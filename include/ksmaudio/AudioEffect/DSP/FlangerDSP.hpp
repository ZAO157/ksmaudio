#pragma once
#include "ksmaudio/AudioEffect/AudioEffect.hpp"
#include "ksmaudio/AudioEffect/Params/FlangerParams.hpp"
#include "ksmaudio/AudioEffect/detail/RingBuffer.hpp"
#include "ksmaudio/AudioEffect/detail/BiquadFilter.hpp"
#include "ksmaudio/AudioEffect/detail/FdnReverb.hpp"
#include "ksmaudio/AudioEffect/detail/Convolver.hpp"
#include <array>

namespace ksmaudio::AudioEffect
{
	class FlangerDSP
	{
	private:
		const DSPCommonInfo m_info;
		detail::RingBuffer<float> m_ringBuffer;
		float m_lfoTimeRate = 0.0f;
		std::array<detail::BiquadFilter<float>, 2> m_lowShelfFilters;

		// Hidden reverb (KSM_DLAY_REVERB, FlangerDSP.cpp): replaces the flanger while delay = 3000 samples and
		// depth = 0 samples; m_reverbAmount crossfades between the two (0 = flanger). The members exist in every
		// build so the class layout does not depend on the flag; without it nothing is allocated or used.
		detail::FdnReverb m_reverb;
		float m_reverbAmount = 0.0f;
		float m_reverbFadeStep = 0.0f;
		// IR mode (KSM_DLAY_REVERB with an IR file, FlangerDSP.cpp): Pro-R 2's response for one exact parameter set;
		// the spectra are shared between instances (IrFile.hpp), this instance holds only its own state
		detail::Convolver m_conv;
		bool m_convUsed = false;

		void processWithReverb(float* pData, std::size_t numFrames, bool bypass, const FlangerDSPParams& params, bool secret);

	public:
		explicit FlangerDSP(const DSPCommonInfo& info);

		void process(float* pData, std::size_t dataSize, bool bypass, const FlangerDSPParams& params);

		void updateParams(const FlangerDSPParams& params);
	};
}
