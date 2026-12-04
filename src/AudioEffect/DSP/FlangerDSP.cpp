#include "ksmaudio/AudioEffect/DSP/FlangerDSP.hpp"
#if KSM_DLAY_REVERB
#include <algorithm>
#include <cmath>
#include "ksmaudio/AudioEffect/detail/IrFile.hpp"
#endif

// KSM_DLAY_REVERB_IR (development; default "dlay_reverb_ir.wav", relative to the working directory): the IR that
// replaces the reverb for one exact parameter set (period 2, delay 3000, depth 0, feedback 80%, stereo width 0%,
// vol 75%, mix 90%), made with tools/reverbtest/make_ir.py from Pro-R 2 renders. Missing file: the fitted reverb
// is used for that set too. Read only in this file.
#ifndef KSM_DLAY_REVERB_IR
#define KSM_DLAY_REVERB_IR "dlay_reverb_ir.wav"
#endif

namespace ksmaudio::AudioEffect
{
	namespace
	{
#if KSM_DLAY_REVERB
		// Hidden reverb (Claude's addition, compiled only with KSM_DLAY_REVERB=true): delay = 3000 samples and depth = 0
		// samples turn the flanger into a stereo reverb, modelled on the flanger itself at the same settings (Claude's fit,
		// 2026-11-28). At delay 3000 / depth 0 the flanger is a 68 ms feedback echo: per pass gain
		// g = feedback * lerp(1, vol, mix) and an RBJ low shelf (250 Hz, Q 0.5, -20 dB). The reverb copies that loop:
		//   feedback, vol, mix -> RT60 = 1.07 x 3 T / -log10(g), T = 3000 / 44100 s (80/75/90: 1.05 s), g capped at 0.97;
		//                  dry = lerp(1, vol, mix) (the flanger's); wet gain so the wet energy equals the flanger's at
		//                  1 kHz, mix^2 gain^4 h^2 / (1 - (g h)^2), via FdnReverb::energyFactor (no level change with size)
		//   low cut     -> the flanger's shelf in every line at -20 dB per T of travel, the rest of the first pass on the input
		//   highs       -> above 5 kHz at 0.7x RT60 (ZAO's "mild low pass"; the flanger itself has none)
		//   period      -> pre-delay (FlangerParams::render): a tempo-synced period gives period / 128, so the
		//                  default 2 is a 1/64 note (31 ms at 120 BPM); "20ms" / "0.05s" is used as is;
		//                  clamped to 0-250 ms
		//   stereoWidth -> room size, 0% = small room (7-20 ms lines) .. 100% = large hall (60-160 ms);
		//                  changes glide (one sample per 4 frames per delay line), so they do not click
		// Releasing the effect (bypass or mix 0) cuts the reverb off within kReverbFadeSec, like the other effects.
		// Calibration: fitted on 108 settings (feedback 0.3-0.95, vol 0.5-1, mix 0.5-1, stereo width 0 / 0.43 / 1),
		// octave bands 63 Hz - 8 kHz, wet energy and Schroeder T30 against the flanger's impulse response (tools/reverbtest)
		constexpr float kSecretDelaySamples = 3000.0f;
		constexpr float kSecretDepthSamples = 0.0f;
		constexpr float kReverbFadeSec = 0.010f; // flanger <-> reverb crossfade
		constexpr float kReverbWetCal = 0.545f;  // wet energy per energyFactor: exact at 80/75/90 (500 Hz-8 kHz, 44.1/48 kHz)
		constexpr float kReverbRtCal = 1.07f;    // centres T30 at 1-4 kHz on the flanger's
		// cap on the loop gain the reverb follows: near 1 the flanger is held back by its delay interpolation (at
		// 48 kHz) and its shelf, the reverb would ring for minutes and its top octaves would build up
		constexpr float kReverbMaxLoopGain = 0.97f; // RT60 <= 5.6 s; feedback/vol/mix 100%: within 1 dB of the flanger below 8 kHz

		// IR mode: the one parameter set the IR was rendered for (ZAO's setting, 2026-11-29)
		bool IsIrPreset(const FlangerDSPParams& params)
		{
			auto same = [](float a, float b) { return std::fabs(a - b) < 1e-4f; };
			return same(params.periodRaw, 2.0f) && same(params.feedback, 0.8f) && same(params.stereoWidth, 0.0f) &&
				same(params.vol, 0.75f) && same(params.mix, 0.9f);
		}

		bool IsSecretReverb(const FlangerDSPParams& params)
		{
			return std::fabs(params.delay - kSecretDelaySamples) < 0.5f && std::fabs(params.depth - kSecretDepthSamples) < 0.5f;
		}
#endif

		float TriangleWithStereoWidth(float timeRate, std::size_t channel, float stereoWidth)
		{
			const float value = detail::Triangle(timeRate);
			if (channel == 0U)
			{
				return value;
			}
			else
			{
				const float shiftedValue = value + stereoWidth;
				return shiftedValue > 1.0f ? 2.0f - shiftedValue : shiftedValue;
			}
		}
	}

	FlangerDSP::FlangerDSP(const DSPCommonInfo& info)
		: m_info(info)
		, m_ringBuffer(
			static_cast<std::size_t>(info.sampleRate) * 3 * info.numChannels, // 3 seconds
			info.numChannels)
	{
		for (auto& filter : m_lowShelfFilters)
		{
			filter.setLowShelfFilter(250.0f, 0.5f, -20.0f, static_cast<float>(info.sampleRate));
		}
#if KSM_DLAY_REVERB
		m_reverb.init(info.sampleRateFloat > 0.0f ? info.sampleRateFloat : 44100.0f);
		m_conv.attach(detail::LoadIrCached(KSM_DLAY_REVERB_IR, info.sampleRateFloat > 0.0f ? info.sampleRateFloat : 44100.0f));
		{
			const float t = kSecretDelaySamples / 44100.0f; // the flanger's echo period (delay is in 44.1 kHz samples)
			m_reverb.setFlangerShelf(250.0f, 0.5f, -20.0f / t, -20.0f);
		}
		m_reverbFadeStep = 1.0f / (std::max)(1.0f, kReverbFadeSec * info.sampleRateFloat);
#endif
	}

	void FlangerDSP::process(float* pData, std::size_t dataSize, bool bypass, const FlangerDSPParams& params)
	{
		if (m_info.isUnsupported || dataSize > m_ringBuffer.size())
		{
			return;
		}

		assert(dataSize % m_info.numChannels == 0);
		const std::size_t numFrames = dataSize / m_info.numChannels;

#if KSM_DLAY_REVERB
		const bool secret = IsSecretReverb(params);
		if (secret || m_reverbAmount > 0.0f)
		{
			processWithReverb(pData, numFrames, bypass, params, secret);
			return;
		}
#endif

		// LFOの三角波はperiodの時間で片道分変化するため、1周期はperiodの2倍
		const float periodSamples = params.period * m_info.sampleRate * 2;
		const float lfoSpeed = periodSamples == 0.0f ? 0.0f : (1.0f / periodSamples);
		if (bypass || params.mix == 0.0f)
		{
			// エフェクトが無効の間も出力へは反映せず、フィードバック成分の書き込みとLFOの位相進行は続ける
			for (std::size_t i = 0; i < numFrames; ++i)
			{
				for (std::size_t channel = 0; channel < m_info.numChannels; ++channel)
				{
					const float lfoValue = TriangleWithStereoWidth(m_lfoTimeRate, channel, params.stereoWidth);
					const float delayFrames = (params.delay + lfoValue * params.depth) * m_info.sampleRateScale;
					const float delayed = m_ringBuffer.hermiteDelay(delayFrames, channel);
					m_ringBuffer.write(m_lowShelfFilters[channel].process(*pData + delayed * params.feedback), channel);
					++pData;
				}
				m_ringBuffer.advanceCursor();

				m_lfoTimeRate += lfoSpeed;
				if (m_lfoTimeRate > 1.0f)
				{
					m_lfoTimeRate = detail::DecimalPart(m_lfoTimeRate);
				}
			}
			return;
		}
		for (std::size_t i = 0; i < numFrames; ++i)
		{
			for (std::size_t channel = 0; channel < m_info.numChannels; ++channel)
			{
				const float lfoValue = TriangleWithStereoWidth(m_lfoTimeRate, channel, params.stereoWidth);
				const float delayFrames = (params.delay + lfoValue * params.depth) * m_info.sampleRateScale;
				const float delayed = m_ringBuffer.hermiteDelay(delayFrames, channel);
				const float gain = std::lerp(1.0f, params.vol, params.mix);
				m_ringBuffer.write(m_lowShelfFilters[channel].process((*pData + delayed * params.feedback) * gain), channel);
				*pData = (*pData + delayed * params.mix) * gain;
				++pData;
			}
			m_ringBuffer.advanceCursor();

			m_lfoTimeRate += lfoSpeed;
			if (m_lfoTimeRate > 1.0f)
			{
				m_lfoTimeRate = detail::DecimalPart(m_lfoTimeRate);
			}
		}
	}

#if KSM_DLAY_REVERB
	// Flanger (unchanged arithmetic) and the hidden reverb, crossfaded per frame
	void FlangerDSP::processWithReverb(float* pData, std::size_t numFrames, bool bypass, const FlangerDSPParams& params, bool secret)
	{
		const std::size_t nch = m_info.numChannels;
		const float periodSamples = params.period * m_info.sampleRate * 2;
		const float lfoSpeed = periodSamples == 0.0f ? 0.0f : (1.0f / periodSamples);
		const bool active = !bypass && params.mix != 0.0f;
		const float gain = std::lerp(1.0f, params.vol, params.mix); // flanger

		// reverb voicing (see the top of the file)
		const float size = detail::FdnReverb::kMinSize + (detail::FdnReverb::kMaxSize - detail::FdnReverb::kMinSize) * std::clamp(params.stereoWidth, 0.0f, 1.0f);
		const float m = std::clamp(params.mix, 0.0f, 1.0f);
		const float g = std::clamp(params.feedback * gain, 0.0f, kReverbMaxLoopGain);
		const float rt60 = g > 0.0f ? -3.0f * kReverbRtCal * (kSecretDelaySamples / 44100.0f) / std::log10(g) : 0.0f;
		m_reverb.setParams(rt60, params.reverbPreDelaySec * 1000.0f, size);
		// the flanger's wet energy at 1 kHz: echoes mix gain^2 h (g h)^(k-1), h = its shelf there
		const float h = m_reverb.shelfGainAt1k(-20.0f);
		const float gh = g * h;
		const float wetEnergy = m * m * gain * gain * gain * gain * h * h / (1.0f - gh * gh);
		const float factor = (std::max)(1e-9f, kReverbWetCal * m_reverb.energyFactor(rt60, size));
		const float mixR = std::sqrt(wetEnergy / factor);
		const float gainR = gain; // dry: the flanger's

		// the reverb is heard only while the effect is on; releasing it cuts the reverb off (10 ms fade)
		const float target = (secret && active) ? 1.0f : 0.0f;
		const bool useIr = m_conv.loaded() && IsIrPreset(params);
		bool used = false;

		for (std::size_t i = 0; i < numFrames; ++i, pData += nch)
		{
			float dry[2] = { pData[0], nch > 1 ? pData[1] : pData[0] };
			float fl[2] = { dry[0], dry[1] };

			// flanger, same as process()
			for (std::size_t channel = 0; channel < nch; ++channel)
			{
				const float lfoValue = TriangleWithStereoWidth(m_lfoTimeRate, channel, params.stereoWidth);
				const float delayFrames = (params.delay + lfoValue * params.depth) * m_info.sampleRateScale;
				const float delayed = m_ringBuffer.hermiteDelay(delayFrames, channel);
				if (active)
				{
					m_ringBuffer.write(m_lowShelfFilters[channel].process((dry[channel] + delayed * params.feedback) * gain), channel);
					fl[channel] = (dry[channel] + delayed * params.mix) * gain;
				}
				else
				{
					m_ringBuffer.write(m_lowShelfFilters[channel].process(dry[channel] + delayed * params.feedback), channel);
				}
			}
			m_ringBuffer.advanceCursor();
			m_lfoTimeRate += lfoSpeed;
			if (m_lfoTimeRate > 1.0f)
			{
				m_lfoTimeRate = detail::DecimalPart(m_lfoTimeRate);
			}

			if (m_reverbAmount < target)
			{
				m_reverbAmount = (std::min)(target, m_reverbAmount + m_reverbFadeStep);
			}
			else if (m_reverbAmount > target)
			{
				m_reverbAmount = (std::max)(target, m_reverbAmount - m_reverbFadeStep);
			}
			const float a = m_reverbAmount;
			if (a == 0.0f)
			{
				continue; // reverb off: the flanger path (dry while released) as it is
			}

			used = true;
			float rv0, rv1;
			if (useIr)
			{
				// Pro-R 2's response (dry tap + tail) in place of the fitted reverb
				m_conv.process(dry[0], dry[1], rv0, rv1);
				m_convUsed = true;
			}
			else
			{
				float wl, wr;
				m_reverb.process(dry[0], dry[1], wl, wr);
				rv0 = dry[0] * gainR + wl * mixR;
				rv1 = dry[1] * gainR + wr * mixR;
			}
			if (nch > 1)
			{
				pData[0] = fl[0] + a * (rv0 - fl[0]);
				pData[1] = fl[1] + a * (rv1 - fl[1]);
			}
			else
			{
				pData[0] = fl[0] + a * (0.5f * (rv0 + rv1) - fl[0]);
			}
		}

		// faded out: drop the tail, so the next press starts from silence
		if (used && m_reverbAmount == 0.0f)
		{
			m_reverb.clear();
			if (m_convUsed)
			{
				m_conv.clear();
				m_convUsed = false;
			}
		}
	}
#endif

	void FlangerDSP::updateParams(const FlangerDSPParams& params)
	{
		// 特に何もしない
	}
}
