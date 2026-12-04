#pragma once
#include <array>
#include <vector>
#include <cmath>
#include <cstddef>
#include <algorithm>

namespace ksmaudio::AudioEffect::detail
{
	// Stereo reverb: pre-delay, input diffusion (4 series all-passes per channel) into an 8-line
	// feedback delay network with a Householder matrix (orthogonal, lossless) and, in each line, a gain
	// from RT60, a low shelf (setFlangerShelf: the flanger's RBJ shelf, its cut scaled by the line length;
	// identity until set) and a high shelf that shortens the decay above kHighHz (Jot-style: the shelf gains
	// follow each line's length, so every line decays at the same rate per band). Each shelf is |H| <= 1 at
	// every frequency (low: RBJ cut with Q <= 0.707; high: convex mix of 1 and LP), so with the orthogonal
	// matrix the loop gain is <= max g_i < 1: stable for any setting. Size scales every delay length (all-passes
	// and lines); a size change moves each length by at most one sample every kSizeSlew frames, so it
	// glides instead of clicking. Written by Claude for the hidden flanger reverb.
	// All memory is allocated in the constructor (for the largest size and pre-delay); process() does
	// no allocation.
	class FdnReverb
	{
	public:
		static constexpr std::size_t kLines = 8;
		static constexpr float kMinSize = 0.25f, kMaxSize = 2.0f;
		static constexpr float kMaxPreDelayMs = 250.0f;
		static constexpr int kSizeSlew = 4;
		// band decay above kHighHz = kHighDecay x RT60 (ZAO's "mild low pass")
		static constexpr float kHighHz = 5000.0f, kHighDecay = 0.7f;

	private:
		// ring of fixed capacity; the delay (len) can change at runtime
		struct Delay
		{
			std::vector<float> buf;
			std::size_t pos = 0;     // write position
			std::size_t len = 1;     // current delay, 1..capacity
			std::size_t target = 1;
			float read() const
			{
				return buf[(pos + buf.size() - len) % buf.size()];
			}
			void write(float v)
			{
				buf[pos] = v;
				pos = (pos + 1 == buf.size()) ? 0 : pos + 1;
			}
			bool glide() // one step toward target; true if len changed
			{
				if (len < target)
				{
					++len;
					return true;
				}
				if (len > target)
				{
					--len;
					return true;
				}
				return false;
			}
		};

		struct AllPass
		{
			Delay d;
			float g = 0.6f;
			float process(float x)
			{
				const float z = d.read();
				const float v = x + g * z;
				d.write(v);
				return z - g * v;
			}
		};

		float m_fs = 44100.0f;
		std::array<float, kLines> m_lineMs{};
		std::array<float, 4> m_diffMsL{}, m_diffMsR{};
		float m_size = -1.0f;
		int m_slew = 0;
		std::array<Delay, kLines> m_lines;
		std::array<float, kLines> m_gain{};  // per-line decay gain
		std::array<float, kLines> m_lpHi{}; // high shelf filter states
		std::array<float, kLines> m_rHi{};  // high shelf gains per line (from g_i)
		float m_aHi = 0.0f;                 // one-pole coefficient
		std::array<AllPass, 4> m_diffL, m_diffR;
		Delay m_preL, m_preR;
		float m_rt60 = -1.0f;
		float m_highHz = kHighHz, m_highDecay = kHighDecay; // setHighShelf (tuning tools); the game keeps the constants

		// Flanger model (setFlangerShelf): an RBJ low shelf in every line whose cut grows with the line's length
		// (dB per second), and the same shelf once on the input
		struct Biquad
		{
			float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f;
			float z1 = 0.0f, z2 = 0.0f;
			float process(float x) // transposed direct form II
			{
				const float y = b0 * x + z1;
				z1 = flush(b1 * x - a1 * y + z2);
				z2 = flush(b2 * x - a2 * y);
				return y;
			}
			void reset()
			{
				z1 = z2 = 0.0f;
			}
			void setLowShelf(float cosW, float sinW, float q, float gainDb)
			{
				const float A = std::pow(10.0f, gainDb / 40.0f);
				const float beta = std::sqrt(A) / q;
				const float a0 = (A + 1.0f) + (A - 1.0f) * cosW + beta * sinW;
				b0 = A * ((A + 1.0f) - (A - 1.0f) * cosW + beta * sinW) / a0;
				b1 = 2.0f * A * ((A - 1.0f) - (A + 1.0f) * cosW) / a0;
				b2 = A * ((A + 1.0f) - (A - 1.0f) * cosW - beta * sinW) / a0;
				a1 = -2.0f * ((A - 1.0f) + (A + 1.0f) * cosW) / a0;
				a2 = ((A + 1.0f) + (A - 1.0f) * cosW - beta * sinW) / a0;
			}
		};
		bool m_shelfModel = false;
		float m_inShelfDb = 0.0f, m_inShelfApplied = 1.0f; // first-pass cut; the cut currently on the input
		float m_shelfCos = 1.0f, m_shelfSin = 0.0f, m_shelfQ = 0.5f, m_shelfDbPerSec = 0.0f, m_shelfAt1k = 0.0f;
		std::array<Biquad, kLines> m_lineShelf;
		Biquad m_inShelfL, m_inShelfR;
		float m_energy = 0.0f;               // decaying peak of the output, for idle detection

		static std::size_t len(float ms, float fs)
		{
			return (std::max)(std::size_t{ 1 }, static_cast<std::size_t>(std::lround(ms * 1e-3f * fs)));
		}

		static float flush(float x)
		{
			return std::fabs(x) < 1e-20f ? 0.0f : x;
		}

	public:
		// Allocates nothing; init() must be called before process(). (FlangerDSP holds one in every build, so
		// its layout does not depend on KSM_DLAY_REVERB, and only allocates it when the reverb is compiled in.)
		FdnReverb() = default;

		explicit FdnReverb(float sampleRate)
		{
			init(sampleRate);
		}

		void init(float sampleRate)
		{
			m_fs = sampleRate;
			// mutually prime-ish lengths, 30-80 ms: a medium hall
			// at size 1: mutually prime-ish lengths, 30-80 ms (a medium hall)
			m_lineMs = { 29.71f, 37.13f, 41.11f, 43.73f, 53.29f, 59.87f, 67.07f, 79.31f };
			m_diffMsL = { 4.77f, 3.59f, 12.73f, 9.31f };
			m_diffMsR = { 4.53f, 3.83f, 12.31f, 9.67f };
			for (std::size_t i = 0; i < kLines; ++i)
			{
				m_lines[i].buf.assign(len(m_lineMs[i] * kMaxSize, m_fs) + 1, 0.0f);
			}
			for (std::size_t i = 0; i < 4; ++i)
			{
				m_diffL[i].d.buf.assign(len(m_diffMsL[i] * kMaxSize, m_fs) + 1, 0.0f);
				m_diffR[i].d.buf.assign(len(m_diffMsR[i] * kMaxSize, m_fs) + 1, 0.0f);
				m_diffL[i].g = m_diffR[i].g = (i < 2) ? 0.7f : 0.6f;
			}
			m_preL.buf.assign(len(kMaxPreDelayMs, m_fs) + 1, 0.0f);
			m_preR.buf.assign(m_preL.buf.size(), 0.0f);
			constexpr float kTwoPi = 6.28318530718f;
			m_aHi = 1.0f - std::exp(-kTwoPi * (std::min)(m_highHz, 0.45f * m_fs) / m_fs);
			setParams(1.5f, 10.0f, 1.0f);
			// start at the target lengths
			for (auto& l : m_lines)
			{
				l.len = l.target;
			}
			for (auto* bank : { &m_diffL, &m_diffR })
			{
				for (auto& a : *bank)
				{
					a.d.len = a.d.target;
				}
			}
			m_preL.len = m_preL.target;
			m_preR.len = m_preR.target;
			updateGains();
		}

		// per-line gain for the current lengths: -60 dB after rt60
		void updateGains()
		{
			if (m_shelfModel)
			{
				// the first arrival also passes one line's shelf: the input takes only the rest of the first-pass cut
				float meanLen = 0.0f;
				for (const auto& l : m_lines)
				{
					meanLen += static_cast<float>(l.len);
				}
				meanLen /= static_cast<float>(kLines);
				const float inDb = (std::min)(0.0f, m_inShelfDb - m_shelfDbPerSec * meanLen / m_fs);
				if (inDb != m_inShelfApplied)
				{
					m_inShelfApplied = inDb;
					m_inShelfL.setLowShelf(m_shelfCos, m_shelfSin, m_shelfQ, inDb);
					m_inShelfR.setLowShelf(m_shelfCos, m_shelfSin, m_shelfQ, inDb);
				}
			}
			for (std::size_t i = 0; i < kLines; ++i)
			{
				const float n = static_cast<float>(m_lines[i].len);
				m_gain[i] = std::pow(10.0f, -3.0f * n / (m_rt60 * m_fs));
				// RT60_band = ratio x RT60  =>  extra gain per pass = g^(1/ratio - 1)
				m_rHi[i] = std::pow(m_gain[i], 1.0f / m_highDecay - 1.0f);
				if (m_shelfModel)
				{
					m_lineShelf[i].setLowShelf(m_shelfCos, m_shelfSin, m_shelfQ, m_shelfDbPerSec * n / m_fs);
				}
			}
		}

		// Replaces the one-pole low decay with the flanger's own loop filter: an RBJ low shelf (hz, q) cutting
		// dbPerSec per second of travel in every line (its gain follows the line length), plus inputDb once on
		// the input (the flanger's first pass). Q <= 0.707 has no bump, so |H| <= 1 and the loop stays stable.
		// Call after init(); allocates nothing.
		void setFlangerShelf(float hz, float q, float dbPerSec, float inputDb)
		{
			constexpr float kTwoPi = 6.28318530718f;
			const float w = kTwoPi * (std::min)(hz, 0.45f * m_fs) / m_fs;
			m_shelfModel = true;
			m_shelfCos = std::cos(w);
			m_shelfSin = std::sin(w);
			m_shelfQ = (std::min)(q, 0.7071f);
			m_shelfDbPerSec = (std::min)(dbPerSec, 0.0f);
			m_inShelfDb = (std::min)(inputDb, 0.0f);
			m_inShelfApplied = 1.0f; // force updateGains to set the input shelf
			// fraction of the shelf's dB cut left at 1 kHz (for energyFactor, shelfGainAt1k), from a -20 dB shelf
			{
				Biquad b;
				b.setLowShelf(m_shelfCos, m_shelfSin, m_shelfQ, -20.0f);
				const float wk = kTwoPi * 1000.0f / m_fs;
				const float c1 = std::cos(wk), c2 = std::cos(2.0f * wk);
				const float nr = b.b0 * b.b0 + b.b1 * b.b1 + b.b2 * b.b2 + 2.0f * (b.b0 * b.b1 + b.b1 * b.b2) * c1 + 2.0f * b.b0 * b.b2 * c2;
				const float dr = 1.0f + b.a1 * b.a1 + b.a2 * b.a2 + 2.0f * (b.a1 + b.a1 * b.a2) * c1 + 2.0f * b.a2 * c2;
				m_shelfAt1k = 10.0f * std::log10(nr / dr) / -20.0f;
			}
			updateGains();
		}

		// Mean over the lines of g^2 / (1 - g^2), g = gain per pass incl. the line's shelf at 1 kHz, for the
		// target lengths at `size`: the wet tail energy of a unit impulse is about kEnergyPerFactor times this
		// (Claude's measurement: within +-0.5 dB for RT60 0.3-3 s, size 0.25-2, at 44.1 and 48 kHz)
		float energyFactor(float rt60Sec, float size) const
		{
			rt60Sec = (std::max)(0.05f, rt60Sec);
			size = std::clamp(size, kMinSize, kMaxSize);
			float sum = 0.0f;
			for (std::size_t i = 0; i < kLines; ++i)
			{
				const float n = static_cast<float>(len(m_lineMs[i] * size, m_fs));
				float g = std::pow(10.0f, -3.0f * n / (rt60Sec * m_fs));
				if (m_shelfModel)
				{
					g *= std::pow(10.0f, m_shelfDbPerSec * n / m_fs * m_shelfAt1k / 20.0f);
				}
				const float g2 = (std::min)(g * g, 0.999999f);
				sum += g2 / (1.0f - g2);
			}
			return sum / static_cast<float>(kLines);
		}

		// High-shelf corner and decay ratio (default kHighHz / kHighDecay). No allocation.
		void setHighShelf(float hz, float decayRatio)
		{
			constexpr float kTwoPi = 6.28318530718f;
			m_highHz = (std::max)(20.0f, hz);
			m_highDecay = std::clamp(decayRatio, 0.05f, 1.0f); // <= 1: the shelf only shortens the decay (|H| <= 1)
			m_aHi = 1.0f - std::exp(-kTwoPi * (std::min)(m_highHz, 0.45f * m_fs) / m_fs);
			updateGains();
		}

		// Linear gain at 1 kHz of a low shelf of setFlangerShelf's shape cutting `db` (approximate for db != -20)
		float shelfGainAt1k(float db) const
		{
			return std::pow(10.0f, db * m_shelfAt1k / 20.0f);
		}

		// rt60Sec: decay time (mid band); preDelayMs 0..kMaxPreDelayMs; size kMinSize..kMaxSize (1 = 30-80 ms lines)
		void setParams(float rt60Sec, float preDelayMs, float size)
		{
			rt60Sec = (std::max)(0.05f, rt60Sec);
			const bool rtChanged = rt60Sec != m_rt60;
			m_rt60 = rt60Sec;
			const std::size_t pre = std::clamp<std::size_t>(len(std::clamp(preDelayMs, 0.0f, kMaxPreDelayMs), m_fs), 1, m_preL.buf.size() - 1);
			m_preL.target = m_preR.target = pre;
			size = std::clamp(size, kMinSize, kMaxSize);
			if (size != m_size)
			{
				m_size = size;
				for (std::size_t i = 0; i < kLines; ++i)
				{
					m_lines[i].target = (std::min)(len(m_lineMs[i] * size, m_fs), m_lines[i].buf.size() - 1);
				}
				for (std::size_t i = 0; i < 4; ++i)
				{
					m_diffL[i].d.target = (std::min)(len(m_diffMsL[i] * size, m_fs), m_diffL[i].d.buf.size() - 1);
					m_diffR[i].d.target = (std::min)(len(m_diffMsR[i] * size, m_fs), m_diffR[i].d.buf.size() - 1);
				}
			}
			if (rtChanged)
			{
				updateGains();
			}
		}

		void clear()
		{
			for (auto& l : m_lines)
			{
				std::fill(l.buf.begin(), l.buf.end(), 0.0f);
			}
			for (auto* bank : { &m_diffL, &m_diffR })
			{
				for (auto& a : *bank)
				{
					std::fill(a.d.buf.begin(), a.d.buf.end(), 0.0f);
				}
			}
			std::fill(m_preL.buf.begin(), m_preL.buf.end(), 0.0f);
			std::fill(m_preR.buf.begin(), m_preR.buf.end(), 0.0f);
			m_lpHi.fill(0.0f);
			for (auto& b : m_lineShelf)
			{
				b.reset();
			}
			m_inShelfL.reset();
			m_inShelfR.reset();
			m_energy = 0.0f;
		}

		// True while the tail is still audible (about -100 dBFS)
		bool ringing() const
		{
			return m_energy > 1e-5f;
		}

		// One stereo frame in, wet stereo frame out (100% wet)
		void process(float inL, float inR, float& outL, float& outR)
		{
			// lengths glide toward their targets (size / pre-delay changes)
			if (++m_slew >= kSizeSlew)
			{
				m_slew = 0;
				bool lines = false;
				for (auto& l : m_lines)
				{
					lines = l.glide() || lines;
				}
				for (auto* bank : { &m_diffL, &m_diffR })
				{
					for (auto& a : *bank)
					{
						a.d.glide();
					}
				}
				m_preL.glide();
				m_preR.glide();
				if (lines)
				{
					updateGains();
				}
			}

			const float pl = m_preL.read(), pr = m_preR.read();
			m_preL.write(m_inShelfL.process(inL));
			m_preR.write(m_inShelfR.process(inR));

			float dl = pl, dr = pr;
			for (auto& a : m_diffL)
			{
				dl = a.process(dl);
			}
			for (auto& a : m_diffR)
			{
				dr = a.process(dr);
			}

			std::array<float, kLines> y{};
			float sum = 0.0f;
			for (std::size_t i = 0; i < kLines; ++i)
			{
				// band decay in the loop: low shelf, then high shelf (rHi x + (1 - rHi) LP_hi x)
				const float x = m_lines[i].read();
				const float x1 = m_lineShelf[i].process(x); // low shelf (identity until setFlangerShelf)
				m_lpHi[i] = flush(m_lpHi[i] + m_aHi * (x1 - m_lpHi[i]));
				const float x2 = m_rHi[i] * x1 + (1.0f - m_rHi[i]) * m_lpHi[i];
				y[i] = x2 * m_gain[i];
				sum += y[i];
			}
			// Householder: A = I - 2/N * 1 1^T (orthogonal), so the loop gain is set by m_gain alone
			const float h = sum * (2.0f / static_cast<float>(kLines));
			for (std::size_t i = 0; i < kLines; ++i)
			{
				const float in = (i < kLines / 2) ? dl : dr;
				m_lines[i].write(flush(y[i] - h + in));
			}

			// decorrelated outputs: different sign patterns over the lines
			outL = 0.35f * (y[0] - y[1] + y[2] + y[3] - y[4] + y[5] - y[6] + y[7]);
			outR = 0.35f * (y[0] + y[1] - y[2] + y[3] + y[4] - y[5] - y[6] - y[7]);

			const float peak = (std::max)(std::fabs(outL), std::fabs(outR));
			m_energy = (std::max)(peak, m_energy * 0.9999f);
		}
	};
}
