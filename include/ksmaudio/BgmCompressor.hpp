#pragma once
// BgmCompressor.hpp - music track compressor (made by Claude, header-only, real-time safe).
//
// A model of FabFilter Pro-C 3 fitted to ZAO's probe render (tools/limtest/prol2, Pro-C 3 with threshold -12 dB,
// ratio 4, attack 20 ms, hold 80 ms, release 160 ms, knee 0, no lookahead, no sidechain EQ, stereo link 80%).
// Fit over the whole gain trace (both channels, every burst): 0.082 dB RMS. The game uses it with the threshold
// at 0 dBFS (Pro-C's -12 dB was a normalisation of the probe) and the 0.8 music trim after it.
//
// Per frame:
//   level   per channel, a fast follower of |x| (detAttackMs / detReleaseMs, linear amplitude): about the
//           short-term average level of the waveform, not its peak;
//   link    d_c = (1 - link) * e_c + link * max(e): each channel's level moves toward the loudest one;
//   curve   soft knee of kneeDb around thresholdDb, ratio above it (reduction in dB, >= 0);
//   gain    smoothed in dB: attack (attackMs) toward more reduction, then hold (holdMs), then release
//           (releaseMs) toward less; one-pole time constants;
//   output  x * 10^(-reduction / 20).
// Below the knee the reduction is exactly 0 and the samples pass bit-exact. No lookahead, no latency.
// Measured Pro-C behaviour that the model does not reproduce: slightly faster reaction on 1-5 ms bursts, and a
// release that gets longer after long overs (99% recovery 330 ms after 5 ms, 510 ms after 2 s; model 347 ms).
#include <vector>
#include <cmath>
#include <cstddef>
#include <algorithm>

namespace ksmaudio
{
	struct BgmCompressorParams
	{
		// fitted values (Pro-C 3 settings above -> model): threshold -12 -> -12.13 dB, ratio 4 -> 3.30,
		// knee 0 -> 7.07 dB, attack 20 ms -> 8.63 ms, hold 80 -> 88.5 ms, release 160 -> 56.0 ms (time
		// constant: 95% in about 3 x 56 = 168 ms), stereo link 80% -> 0.816; level follower 2.20 / 9.92 ms
		double thresholdDb = -0.128; // the game's 0 dB setting plus the fitted offset
		double ratio = 3.300;
		double kneeDb = 7.074;
		double detAttackMs = 2.198;
		double detReleaseMs = 9.920;
		double attackMs = 8.632;
		double holdMs = 88.54;
		double releaseMs = 55.98;
		double link = 0.8163;
		double makeupDb = 0.0;
	};

	class BgmCompressor
	{
	public:
		using Params = BgmCompressorParams;

	private:
		Params m_p;
		double m_rate = 48000.0;
		std::size_t m_chans = 2;
		double m_aDet = 1.0, m_rDet = 1.0, m_aGain = 1.0, m_rGain = 1.0;
		int m_holdLen = 0;
		double m_slope = 0.75, m_lo = 0.0, m_hi = 0.0; // 1 - 1/ratio; knee edges (dB)
		double m_kneeStartLin = 1.0;                     // level below which the curve gives 0
		double m_makeup = 1.0;
		std::vector<double> m_env, m_gr;
		std::vector<int> m_hold;
		double m_minGain = 1.0;

		static double coef(double rate, double ms)
		{
			return ms > 0.0 ? 1.0 - std::exp(-1.0 / (rate * ms / 1000.0)) : 1.0;
		}

		double curve(double levelDb) const // reduction in dB
		{
			const double o = levelDb - m_p.thresholdDb;
			if (m_p.kneeDb > 0.0)
			{
				if (levelDb <= m_lo)
				{
					return 0.0;
				}
				if (levelDb >= m_hi)
				{
					return m_slope * o;
				}
				const double t = o + m_p.kneeDb / 2.0;
				return m_slope * t * t / (2.0 * m_p.kneeDb);
			}
			return o > 0.0 ? m_slope * o : 0.0;
		}

	public:
		BgmCompressor() = default;

		BgmCompressor(double sampleRate, std::size_t numChannels, const Params& params = {})
		{
			reset(sampleRate, numChannels, params);
		}

		// Allocates (not on the audio thread)
		void reset(double sampleRate, std::size_t numChannels, const Params& params = {})
		{
			m_rate = sampleRate > 0.0 ? sampleRate : 48000.0;
			m_chans = (std::max)(std::size_t{ 1 }, numChannels);
			m_env.assign(m_chans, 0.0);
			m_gr.assign(m_chans, 0.0);
			m_hold.assign(m_chans, 0);
			setParams(params);
		}

		// No allocation; the state is kept
		void setParams(const Params& p)
		{
			m_p = p;
			m_aDet = coef(m_rate, p.detAttackMs);
			m_rDet = coef(m_rate, p.detReleaseMs);
			m_aGain = coef(m_rate, p.attackMs);
			m_rGain = coef(m_rate, p.releaseMs);
			m_holdLen = static_cast<int>(std::lround((std::max)(0.0, p.holdMs) * m_rate / 1000.0));
			m_slope = 1.0 - 1.0 / (std::max)(1.0, p.ratio);
			m_lo = p.thresholdDb - (std::max)(0.0, p.kneeDb) / 2.0;
			m_hi = p.thresholdDb + (std::max)(0.0, p.kneeDb) / 2.0;
			m_kneeStartLin = std::pow(10.0, (p.kneeDb > 0.0 ? m_lo : p.thresholdDb) / 20.0);
			m_makeup = std::pow(10.0, p.makeupDb / 20.0);
		}

		const Params& params() const
		{
			return m_p;
		}

		std::size_t numChannels() const
		{
			return m_chans;
		}

		// Interleaved float samples, in place
		void process(float* buf, std::size_t frames)
		{
			const std::size_t nch = m_chans;
			const double k = std::clamp(m_p.link, 0.0, 1.0);
			double minG = 1.0;
			for (std::size_t f = 0; f < frames; ++f, buf += nch)
			{
				double m = 0.0;
				for (std::size_t c = 0; c < nch; ++c)
				{
					const double a = std::fabs(static_cast<double>(buf[c]));
					double& e = m_env[c];
					e += (a > e ? m_aDet : m_rDet) * (a - e);
					if (e < 1e-20)
					{
						e = 0.0; // no denormals in silence
					}
					m = (std::max)(m, e);
				}
				for (std::size_t c = 0; c < nch; ++c)
				{
					const double d = (1.0 - k) * m_env[c] + k * m;
					const double target = d > m_kneeStartLin ? curve(20.0 * std::log10(d)) : 0.0;
					double& gr = m_gr[c];
					if (target > gr)
					{
						gr += m_aGain * (target - gr);
						m_hold[c] = m_holdLen;
					}
					else if (m_hold[c] > 0)
					{
						--m_hold[c];
					}
					else
					{
						gr += m_rGain * (target - gr);
						if (gr < 1e-6)
						{
							gr = 0.0; // released: exactly unity again
						}
					}
					if (gr > 0.0)
					{
						const double g = std::pow(10.0, -gr / 20.0);
						minG = (std::min)(minG, g);
						buf[c] = static_cast<float>(buf[c] * g);
					}
					if (m_makeup != 1.0)
					{
						buf[c] = static_cast<float>(buf[c] * m_makeup);
					}
				}
			}
			m_minGain = (std::min)(m_minGain, minG);
		}

		// Smallest gain since the last call (metering)
		double takeMinGain()
		{
			const double g = m_minGain;
			m_minGain = 1.0;
			return g;
		}
	};
}
