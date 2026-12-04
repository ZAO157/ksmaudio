#include "ksmaudio/AudioEffect/DSP/SidechainDSP.hpp"
#include <cmath>
#include <algorithm>

namespace ksmaudio::AudioEffect
{
	// Ducking envelope of a sidechained compressor, in dB: attack from the gain at the trigger down to the
	// target (-20 log10(ratio)), hold, then release back to 0 dB. Each segment is linear in dB, i.e.
	// exponential in amplitude, like a compressor's gain reduction. A trigger during the release (or the
	// attack/hold) starts the new attack from the current gain, so the gain never jumps.
	// The times come from the chart (attack_time / hold_time / release_time); release_time defaults to
	// 1/8, so the release follows the BPM as before.
	float SidechainDSP::gainDb(float targetDb) const
	{
		if (!m_triggered)
		{
			return 0.0f;
		}
		if (m_cursorFrames < m_attackFrames)
		{
			const float t = static_cast<float>(m_cursorFrames) / static_cast<float>(m_attackFrames);
			return std::lerp(m_attackStartDb, targetDb, t);
		}
		else if (m_cursorFrames < m_attackFrames + m_holdFrames)
		{
			return targetDb;
		}
		else if (m_cursorFrames < m_attackFrames + m_holdFrames + m_releaseFrames)
		{
			const float t = static_cast<float>(m_cursorFrames - (m_attackFrames + m_holdFrames)) / static_cast<float>(m_releaseFrames);
			return std::lerp(targetDb, 0.0f, t);
		}
		else
		{
			return 0.0f;
		}
	}

	SidechainDSP::SidechainDSP(const DSPCommonInfo& info)
		: m_info(info)
	{
	}

	void SidechainDSP::process(float* pData, std::size_t dataSize, bool bypass, const SidechainDSPParams& params)
	{
		if (m_info.isUnsupported || bypass)
		{
			return;
		}

		assert(dataSize % m_info.numChannels == 0);
		const std::size_t numFrames = dataSize / m_info.numChannels;

		// ratioが1未満だと増幅、0だとゼロ除算になるため、下限を設ける
		const float ratio = (std::max)(params.ratio, 1.0f);

		for (std::size_t i = 0; i < numFrames; ++i)
		{
			if (m_framesUntilTrigger >= 0)
			{
				--m_framesUntilTrigger;
				if (m_framesUntilTrigger < 0)
				{
					// トリガ更新
					m_cursorFrames = 0;
					m_attackStartDb = m_gainDb;
					m_triggered = true;
					m_attackFrames = static_cast<std::size_t>(params.attackTime * m_info.sampleRate);
					m_holdFrames = static_cast<std::size_t>(params.holdTime * m_info.sampleRate);
					m_releaseFrames = static_cast<std::size_t>(params.releaseTime * m_info.sampleRate);
					m_framesUntilTrigger = -1;
				}
			}

			// ratio r ducks to 1 / r at full depth, as before
			const float targetDb = -20.0f * std::log10(ratio);
			m_gainDb = gainDb(targetDb);
			const float gain = m_gainDb == 0.0f ? 1.0f : std::pow(10.0f, m_gainDb / 20.0f);
			for (std::size_t channel = 0; channel < m_info.numChannels; ++channel)
			{
				*pData *= gain;
				++pData;
			}
			++m_cursorFrames;
		}
	}

	void SidechainDSP::updateParams(const SidechainDSPParams& params)
	{
		// トリガ更新までのフレーム数を計算
		if (params.secUntilTrigger >= 0.0f) // 負の値は無視
		{
			const std::ptrdiff_t newFramesUntilTrigger = static_cast<std::ptrdiff_t>(params.secUntilTrigger * m_info.sampleRate);

			// 前回より小さい場合のみ反映(トリガ発生寸前に次の時間が入ることでトリガが抜ける現象を回避するため)
			if (m_framesUntilTrigger < 0 || m_framesUntilTrigger > newFramesUntilTrigger)
			{
				m_framesUntilTrigger = newFramesUntilTrigger;
			}
		}
	}

	void SidechainDSP::reset()
	{
		m_cursorFrames = 0U;
		m_framesUntilTrigger = -1;
		m_gainDb = 0.0f;
		m_attackStartDb = 0.0f;
		m_triggered = false;
	}
}
