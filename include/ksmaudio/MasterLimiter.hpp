// MasterLimiter.hpp - master-bus soft-over shaper + two-stage lookahead peak limiter
// (transient stage + release stage, modelled on the structure described in the FabFilter
// Pro-L 2 manual). Interleaved float, any channel count. No allocation in process().
//
// Signal flow per frame:
//   1. Soft-over shaper (memoryless, per sample):
//        |x| <= T            : y = x                        (bit-exact identity below threshold)
//        |x| >  T, d = |x|-T : y = sign(x) * (T + r*((1-s)*tanh(d/r) + s*d/r))
//      Slope 1 and curvature 0 at T, slope in (s,1] above T: monotonic, never saturates.
//   2. Required gain per channel r_ch = min(1, c/|x_ch|). Transient-stage requirement is
//      partially linked (geometric blend):  t_ch = r_ch^(1-k) * min_ch(r)^k,  k = transientLink.
//      Since min_ch(r) <= r_ch, t_ch <= r_ch.
//      h_ch = sliding-window minimum of t_ch over L samples, hl = same for min_ch(r).
//   3. Release stage (fully linked, slow): s follows hl with attackMs going down and
//      slowReleaseMs going up. Isolated peaks barely move it; sustained overs settle into it.
//   4. Transient stage (per channel, fast): f_ch = min(h_ch / s, f_ch + (1-f_ch)*a_fast).
//      It takes whatever the release stage has not, and recovers in fastReleaseMs.
//   5. e_ch = s * f_ch <= h_ch. Output gain g_ch = box average of e_ch over L (attack ramp),
//      applied to x_ch delayed by L-1. Bound: e_ch[m] <= h_ch[m] <= r_ch[j] for every j in the
//      window, so |output| <= c for every sample (up to float rounding).
//
// attackMs <= 0 disables the release stage (s = 1); with transientLink = 1 the limiter is then
// identical to the previous single-stage version (release = fastReleaseMs).
// True peak (Params::truePeak): detection also looks at 3 interpolated points between samples
// (4x, 8-tap windowed sinc), so inter-sample peaks are limited too. This adds kTpDelay = 3 frames
// of latency. Sample peaks stay strictly <= c. Measured true-peak residual (16x reference) is about
// +0.02 dB on a worst-case 12 kHz tone and on mixed material; short bursts above ~14 kHz can read
// up to ~0.5 dB low, so a small ceiling margin (e.g. -0.1 dBTP) is enough.
// Latency: delaySec(rate) = (L-1+D)/rate exactly (D = 3 with truePeak, else 0). Add it to the
// output latency.
#pragma once
#include <vector>
#include <cmath>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstddef>

class MasterLimiter {
public:
	struct Params {
		// Timing defaults: between a fit of this model to FabFilter Pro-L 2 (Modern, default settings;
		// measured gain curve: fast ~0.5-15 ms, attack ~50-70 ms, release ~470-500 ms, link ~0.45)
		// and lower distortion. Pro-L's ~50 ms look-ahead stage is not reproduced (latency).
		double lookaheadMs = 0.2;     // transient-stage lookahead (added latency, plus true-peak delay); 0.2 ms keeps attacks (ZAO)
		double fastReleaseMs = 7.5;   // transient-stage recovery
		double attackMs = 60.0;       // how quickly the release stage engages; <= 0 disables it
		double slowReleaseMs = 480.0; // release-stage recovery
		double transientLink = 0.5;   // 0 = independent channels, 1 = fully linked (transient stage)
		double ceilingDb = 0.0;       // output ceiling (dBFS, or dBTP with truePeak)
		double softThresholdDb = 6.0; // shaper threshold (dBFS); identity at or below; only big spikes
		double softKnee = 0.2;        // shaper knee width relative to the threshold
		double softSlope = 0.27;      // shaper tail slope in (0,1); >= 1 turns the shaper off
		bool truePeak = true;         // detect 4x-oversampled (inter-sample) peaks; adds 3 samples latency
	};

private:
	struct Item {
		std::int64_t idx;
		double v;
	};
	// sliding-window minimum over the last L values (monotonic ring deque, capacity L)
	struct WinMin {
		std::vector<Item> q;
		int head = 0, size = 0, L = 1;
		void reset(int len) {
			L = len;
			q.assign(L, Item{0, 1.0});
			head = size = 0;
		}
		Item& at(int i) {
			return q[(head + i) % L];
		}
		double push(std::int64_t n, double v) {
			while (size && at(size - 1).v >= v)
				--size;
			if (size == L) {
				head = (head + 1) % L;
				--size;
			}
			at(size++) = {n, v};
			while (at(0).idx <= n - L) {
				head = (head + 1) % L;
				--size;
			}
			return at(0).v;
		}
	};
	// 4x true-peak interpolator: 8-tap polyphase windowed sinc for the points 1/4, 2/4, 3/4
	// between frames m-1 and m (taps cover x[m-4]..x[m+3], so detection runs kTpDelay frames late)
	static constexpr int kTpTaps = 8, kTpDelay = 3;
	double m_tpCoef[3][kTpTaps] = {};
	void initTruePeak() {
		const double pi = 3.14159265358979323846;
		auto bessel0 = [](double x) { double s = 1, t = 1; for (int k = 1; k < 30; ++k) { t *= (x / (2 * k)) * (x / (2 * k)); s += t; } return s; };
		const double beta = 6.0, half = kTpTaps / 2.0;
		for (int ph = 0; ph < 3; ++ph) {
			const double frac = (ph + 1) / 4.0; // position after x[m-1]
			double sum = 0;
			for (int i = 0; i < kTpTaps; ++i) {
				const double t = (i - (kTpTaps / 2 - 1)) - frac; // tap i holds x[m-4+i]; x[m-1] is i = 3
				const double sinc = t == 0 ? 1.0 : std::sin(pi * t) / (pi * t);
				const double w = std::fabs(t) >= half ? 0.0 : bessel0(beta * std::sqrt(1 - (t / half) * (t / half))) / bessel0(beta);
				sum += m_tpCoef[ph][i] = sinc * w;
			}
			for (double& c : m_tpCoef[ph]) c /= sum; // unity DC gain
		}
	}

	struct Chan {
		WinMin win;
		double hist[kTpTaps] = {}; // last kTpTaps shaped input samples (ring)
		double f = 1.0, eSum = 1.0;
		int idle = 0; // consecutive frames with e == 1
		std::vector<double> eBuf;
	};

	int m_L = 1, m_chans = 2, m_D = 0; // m_D = true-peak detection delay (0 or kTpDelay)
	double m_c = 1.0, m_k = 0.5;
	double m_aFast = 0.0, m_aAtt = 0.0, m_aSlowRel = 0.0, m_s = 1.0;
	bool m_slowStage = true;
	std::int64_t m_n = 0;
	std::vector<float> m_delay;
	std::vector<Chan> m_ch;
	WinMin m_linkWin;
	std::vector<double> m_r, m_t; // per-frame scratch, sized in reset()

	float m_softT = 1.0f, m_softR = 0.2f, m_softS = 1.0f;

	std::atomic<float> m_minGain{1.0f}; // gain-reduction meter (minimum gain since last read)

	static double coef(double rate, double ms) {
		return 1.0 - std::exp(-1.0 / (rate * (std::max)(0.01, ms) / 1000.0));
	}
	// Releases aim slightly above their target and are clamped, so the gain reaches exactly 1
	// in finite time (quiet audio becomes bit-exact again a few time constants after an over).
	static constexpr double kOvershoot = 1e-3;

	float softOver(float x) const {
		const float m = std::fabs(x);
		if (m <= m_softT)
			return x;
		const float t = (m - m_softT) / m_softR;
		return std::copysign(m_softT + m_softR * ((1.0f - m_softS) * std::tanh(t) + m_softS * t), x);
	}

public:
	void reset(double rate, int chans, const Params& p) {
		chans = (std::max)(1, chans);
		m_L = static_cast<int>(std::lround(rate * (std::max)(0.0, p.lookaheadMs) / 1000.0)) + 1;
		m_chans = chans;
		m_D = p.truePeak ? kTpDelay : 0;
		if (p.truePeak)
			initTruePeak();
		m_c = std::pow(10.0, p.ceilingDb / 20.0);
		m_k = std::clamp(p.transientLink, 0.0, 1.0);
		m_aFast = coef(rate, p.fastReleaseMs);
		m_slowStage = p.attackMs > 0.0;
		m_aAtt = m_slowStage ? coef(rate, p.attackMs) : 0.0;
		m_aSlowRel = coef(rate, p.slowReleaseMs);
		m_s = 1.0;
		m_n = 0;
		m_delay.assign(static_cast<std::size_t>(m_L + m_D) * chans, 0.0f);
		m_ch.assign(chans, Chan{});
		for (auto& c : m_ch) {
			c.win.reset(m_L);
			c.eBuf.assign(m_L, 1.0);
			c.eSum = m_L;
			c.f = 1.0;
			c.idle = m_L;
		}
		m_linkWin.reset(m_L);
		m_r.assign(chans, 1.0);
		m_t.assign(chans, 1.0);

		m_softT = static_cast<float>(std::pow(10.0, p.softThresholdDb / 20.0));
		m_softR = static_cast<float>((std::max)(1e-4, p.softKnee)) * m_softT;
		m_softS = static_cast<float>((std::max)(0.0, p.softSlope));
		m_minGain.store(1.0f, std::memory_order_relaxed);
	}

	double delaySec(double rate) const {
		return (m_L - 1 + m_D) / rate;
	}
	int channels() const {
		return m_chans;
	}
	// Minimum applied gain since the previous call (1 = no limiting). Safe from any thread.
	float takeMinGain() {
		return m_minGain.exchange(1.0f, std::memory_order_relaxed);
	}

	void process(float* buf, std::size_t frames) {
		const bool shape = m_softS < 1.0f;
		double minG = 1.0;
		for (std::size_t f = 0; f < frames; ++f, ++m_n) {
			float* x = buf + f * m_chans;

			// 1. soft-over shaper (the limiter measures and delays the shaped signal)
			if (shape)
				for (int ch = 0; ch < m_chans; ++ch)
					x[ch] = softOver(x[ch]);

			// 2. required gains, partially linked transient requirement
			double rMin = 1.0;
			const int hs = static_cast<int>(m_n % kTpTaps); // ring slot of x[n]
			for (int ch = 0; ch < m_chans; ++ch) {
				double a = std::fabs(static_cast<double>(x[ch]));
				if (m_D) {
					// peak of frame m = n - kTpDelay: the sample itself and the 3 points before it
					double* hb = m_ch[ch].hist;
					hb[hs] = x[ch];
					a = std::fabs(hb[(hs + kTpTaps - kTpDelay) % kTpTaps]);
					for (int ph = 0; ph < 3; ++ph) {
						double y = 0;
						for (int i = 0; i < kTpTaps; ++i) // tap i = x[n-kTpTaps+1+i]
							y += m_tpCoef[ph][i] * hb[(hs + 1 + i) % kTpTaps];
						a = (std::max)(a, std::fabs(y));
					}
				}
				m_r[ch] = a > m_c ? m_c / a : 1.0;
				rMin = (std::min)(rMin, m_r[ch]);
			}
			for (int ch = 0; ch < m_chans; ++ch)
				m_t[ch] = (rMin == 1.0) ? 1.0
						  : (m_k == 1.0) ? rMin
										 : std::pow(m_r[ch], 1.0 - m_k) * std::pow(rMin, m_k);
			const double hl = m_linkWin.push(m_n, rMin);

			// 3. release stage (linked)
			if (m_slowStage) {
				if (hl < m_s)
					m_s += (hl - m_s) * m_aAtt;
				else
					m_s = (std::min)(1.0, m_s + (hl + kOvershoot - m_s) * m_aSlowRel);
			}

			// 4-5. transient stage, attack ramp, delay line
			const int slot = static_cast<int>(m_n % m_L);
			const int Ld = m_L + m_D; // delay line: write x[n], read x[n-L+1-D]
			float* w = m_delay.data() + static_cast<std::size_t>(m_n % Ld) * m_chans;
			const float* rd = m_delay.data() + static_cast<std::size_t>((m_n + 1) % Ld) * m_chans;
			for (int ch = 0; ch < m_chans; ++ch)
				w[ch] = x[ch];
			for (int ch = 0; ch < m_chans; ++ch) {
				Chan& c = m_ch[ch];
				const double h = c.win.push(m_n, m_t[ch]);
				c.f = (std::min)({h / m_s, 1.0, c.f + (1.0 + kOvershoot - c.f) * m_aFast});
				const double e = m_s * c.f;
				c.eSum += e - c.eBuf[slot];
				c.eBuf[slot] = e;
				c.idle = (e == 1.0) ? (std::min)(c.idle + 1, m_L) : 0;
				if (c.idle == m_L)
					c.eSum = m_L; // whole window is exactly 1: drop accumulated rounding
				const double g = c.eSum / m_L;
				minG = (std::min)(minG, g);
				x[ch] = rd[ch] * static_cast<float>(g);
			}
		}
		// meter: keep the minimum across callbacks until someone reads it
		float cur = m_minGain.load(std::memory_order_relaxed);
		while (minG < cur && !m_minGain.compare_exchange_weak(cur, static_cast<float>(minG), std::memory_order_relaxed)) {
		}
	}
};