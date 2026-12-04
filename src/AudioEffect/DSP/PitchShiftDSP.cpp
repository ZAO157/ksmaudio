#include "ksmaudio/AudioEffect/DSP/PitchShiftDSP.hpp"
#include <cmath>
#include <algorithm>
#include <cassert>
#include <numbers>

namespace
{
	// Synthesis segment D in samples at 44.1 kHz (scaled by sampleRateScale): the default chunk size of
	// the previous time-domain shifter, so the wet delay (D - 1) stays the same (~16 ms).
	constexpr float kSegLen441 = 700.0f;
	// Analysis window N at 44.1 kHz (~85 ms): sets the frequency resolution, not the delay.
	constexpr float kAnaLen441 = 3750.0f;
	// Hop = D / kHopDiv
	constexpr std::size_t kHopDiv = 4;

	// Transient detection: fraction of bins whose magnitude rose by more than 3 dB since the previous
	// hop. Phases are reset on the rising edge above this fraction.
	constexpr float kTransientThreshold = 0.35f;
	constexpr float kRise3dB = 1.4125375f; // 10^(3/20)

	// Envelope correction
	constexpr double kEnvLoHz = 150.0;         // lowest band centre
	constexpr double kEnvHiHz = 16000.0;       // highest band centre (also at most 0.45 fs)
	constexpr double kEnvBandsPerOctave = 3.0;
	constexpr double kEnvAttackMs = 0.5;
	constexpr double kEnvHoldMs = 20.0;
	constexpr double kEnvReleaseMs = 15.0;
	constexpr double kEnvMinCycles = 8.0;      // attack, hold and release last at least this many periods of fc
	constexpr double kEnvSlowMs = 80.0;        // reference envelope for the shape
	constexpr double kEnvGainSmoothMs = 0.3;
	constexpr double kEnvLookaheadMs = 1.0;    // the input shape leads the output by this much
	constexpr double kEnvCutDb = 24.0;
	constexpr double kEnvBoostDb = 3.0;
	constexpr double kEnvSettleSec = 0.005;    // after a resume: settle, then fade in (each this long)
	constexpr std::size_t kEnvMaxChannels = 8; // more channels: no envelope correction
	constexpr double kEnvEps = 1e-6;           // envelope floor (about -120 dBFS): silence reads as shape 1
	// States below this are set to 0. In digital silence the filter and follower states decay
	// exponentially into subnormal numbers, which are 20-30 times slower on x86 without flush-to-zero
	// (measured: 30-90% of a core in a long silence instead of 2-8%).
	constexpr double kEnvFlush = 1e-30;

	double flushTiny(double x)
	{
		return (std::fabs(x) < kEnvFlush) ? 0.0 : x;
	}

	constexpr double kPi = std::numbers::pi;
	constexpr double kTwoPi = 2.0 * std::numbers::pi;

	double princarg(double x)
	{
		return x - kTwoPi * std::round(x / kTwoPi);
	}

	std::size_t nextPow2(std::size_t n)
	{
		std::size_t p = 1;
		while (p < n)
		{
			p <<= 1;
		}
		return p;
	}
}

namespace ksmaudio::AudioEffect
{
	PitchShiftDSP::PitchShiftDSP(const DSPCommonInfo& info)
		: m_info(info)
	{
		if (m_info.isUnsupported)
		{
			return;
		}

		const auto scaled = [this](float len441, std::size_t multiple) {
			const auto n = static_cast<std::size_t>(std::lround(len441 * m_info.sampleRateScale / static_cast<float>(multiple)));
			return (std::max)(std::size_t{ 16 }, n) * multiple;
		};
		m_segLen = scaled(kSegLen441, 2 * kHopDiv); // D/2 and D/kHopDiv are integers
		m_hop = m_segLen / kHopDiv;
		m_anaLen = (std::max)(scaled(kAnaLen441, 2), 2 * m_segLen);
		m_fftSize = nextPow2(m_anaLen);
		m_bins = m_fftSize / 2 + 1;
		const std::size_t N = m_anaLen, D = m_segLen, halfD = D / 2;
		m_centre = N - halfD; // peak of the analysis window
		m_ringLen = N + D;

		// analysis: sqrt-Hann rise over [0, N - D/2), sqrt-Hann fall over the newest D/2 samples
		// synthesis: Hann(D) / analysis over the newest D samples, zero elsewhere
		const auto hann = [](double i, double len) { return 0.5 - 0.5 * std::cos(kTwoPi * i / len); };
		m_anaWin.resize(N);
		m_synWin.assign(N, 0.0f);
		for (std::size_t i = 0; i < N; ++i)
		{
			const double a = (i < m_centre) ? hann(static_cast<double>(i), 2.0 * static_cast<double>(m_centre))
											: hann(static_cast<double>(i - (N - D)), static_cast<double>(D));
			m_anaWin[i] = static_cast<float>(std::sqrt(a));
		}
		// Hann(D) at hop H overlap-adds to D / (2H)
		const double scale = 2.0 * static_cast<double>(m_hop) / static_cast<double>(D) / static_cast<double>(m_fftSize);
		for (std::size_t i = N - D; i < N; ++i)
		{
			const double h = hann(static_cast<double>(i - (N - D)), static_cast<double>(D));
			const double a = m_anaWin[i];
			m_synWin[i] = a > 0.0 ? static_cast<float>(h / a * scale) : 0.0f;
		}

		// envelope correction bands
		{
			const double fs = static_cast<double>(m_info.sampleRateFloat);
			const double hi = (std::min)(kEnvHiHz, 0.45 * fs);
			const auto coef = [fs](double ms) { return 1.0 - std::exp(-1.0 / (ms * 1e-3 * fs)); };
			const auto lookahead = static_cast<std::size_t>(kEnvLookaheadMs * 1e-3 * fs);
			const std::size_t delay = (m_segLen - 1 > lookahead) ? m_segLen - 1 - lookahead : 0;
			const double step = std::pow(2.0, 1.0 / kEnvBandsPerOctave);
			for (double fc = kEnvLoHz; fc <= hi; fc *= step)
			{
				EnvBand band;
				band.q = std::sqrt(step) / (step - 1.0);
				band.wet = bandPass(fc, band.q, fs);
				band.on = true;
				band.dRatio.assign(delay + 1, 1.0f);
				const double cyclesMs = 1e3 * kEnvMinCycles / fc;
				band.ka = coef((std::max)(kEnvAttackMs, cyclesMs));
				band.kr = coef((std::max)(kEnvReleaseMs, cyclesMs));
				band.holdLen = static_cast<std::size_t>((std::max)(kEnvHoldMs, cyclesMs) * 1e-3 * fs);
				m_env.push_back(std::move(band));
				m_envFc.push_back(fc);
			}
			m_envState.assign(m_env.size() * m_info.numChannels * 8, 0.0);
			m_envBp.assign(m_info.numChannels, 0.0);
			m_envKs = coef(kEnvSlowMs);
			m_envKg = coef(kEnvGainSmoothMs);
			m_envGainMin = std::pow(10.0, -kEnvCutDb / 20.0);
			m_envGainMax = std::pow(10.0, kEnvBoostDb / 20.0);
		}

		m_fftBuf.resize(m_fftSize);
		m_twiddle.resize(m_fftSize / 2);
		for (std::size_t k = 0; k < m_fftSize / 2; ++k)
		{
			const double a = -kTwoPi * static_cast<double>(k) / static_cast<double>(m_fftSize);
			m_twiddle[k] = cpx(static_cast<float>(std::cos(a)), static_cast<float>(std::sin(a)));
		}
		m_bitrev.resize(m_fftSize);
		std::size_t bits = 0;
		while ((std::size_t{ 1 } << bits) < m_fftSize)
		{
			++bits;
		}
		for (std::size_t i = 0; i < m_fftSize; ++i)
		{
			std::uint32_t r = 0;
			for (std::size_t b = 0; b < bits; ++b)
			{
				if (i & (std::size_t{ 1 } << b))
				{
					r |= std::uint32_t{ 1 } << (bits - 1 - b);
				}
			}
			m_bitrev[i] = r;
		}

		m_peaks.reserve(m_bins);
		m_magRef.resize(m_bins);
		m_delta.resize(m_bins);
		m_prevDelta.resize(m_bins);
		m_ch.resize(m_info.numChannels);
		for (auto& c : m_ch)
		{
			c.in.resize(m_ringLen);
			c.out.resize(m_segLen);
			c.mag.resize(m_bins);
			c.prevMag.resize(m_bins);
			c.phase.resize(m_bins);
			c.prevPhase.resize(m_bins);
			c.spec.resize(m_bins);
			c.outSpec.resize(m_bins);
		}
		clearState();
	}

	void PitchShiftDSP::clearState()
	{
		for (auto& c : m_ch)
		{
			std::fill(c.in.begin(), c.in.end(), 0.0f);
			std::fill(c.out.begin(), c.out.end(), 0.0f);
			std::fill(c.prevMag.begin(), c.prevMag.end(), 0.0f);
			std::fill(c.prevPhase.begin(), c.prevPhase.end(), 0.0f);
		}
		std::fill(m_prevDelta.begin(), m_prevDelta.end(), 0.0);
		envReset();
		m_time = 0;
		m_hopCount = 0;
		m_prevTransientScore = 0.0f;
		m_cutActive = false;
		m_resetPhases = true;
		m_idle = true;
	}

	// Attack position within the newest D samples: the first sample above half of their peak
	std::size_t PitchShiftDSP::findOnset(std::size_t end) const
	{
		const std::size_t R = m_ringLen, D = m_segLen;
		float peak = 0.0f;
		for (const auto& c : m_ch)
		{
			for (std::size_t t = end - D; t < end; ++t)
			{
				peak = (std::max)(peak, std::fabs(c.in[t % R]));
			}
		}
		for (std::size_t t = end - D; t < end; ++t)
		{
			for (const auto& c : m_ch)
			{
				if (std::fabs(c.in[t % R]) >= 0.5f * peak)
				{
					return t;
				}
			}
		}
		return end - D;
	}

	// In-place radix-2 FFT of m_fftBuf (forward: e^{-j}, inverse: e^{+j}, unnormalized)
	void PitchShiftDSP::fft(bool inverse)
	{
		const std::size_t n = m_fftSize;
		for (std::size_t i = 0; i < n; ++i)
		{
			const std::size_t r = m_bitrev[i];
			if (i < r)
			{
				std::swap(m_fftBuf[i], m_fftBuf[r]);
			}
		}
		for (std::size_t len = 2; len <= n; len <<= 1)
		{
			const std::size_t half = len / 2;
			const std::size_t step = n / len;
			for (std::size_t i = 0; i < n; i += len)
			{
				for (std::size_t j = 0; j < half; ++j)
				{
					const cpx w = inverse ? std::conj(m_twiddle[j * step]) : m_twiddle[j * step];
					const cpx t = w * m_fftBuf[i + j + half];
					m_fftBuf[i + j + half] = m_fftBuf[i + j] - t;
					m_fftBuf[i + j] += t;
				}
			}
		}
	}

	// Magnitudes and phases; returns the fraction of bins that rose by more than 3 dB
	float PitchShiftDSP::analyse(Channel& c)
	{
		const float floor = 1e-5f * static_cast<float>(m_anaLen); // roughly -100 dBFS
		std::size_t rising = 0;
		for (std::size_t k = 0; k < m_bins; ++k)
		{
			c.mag[k] = std::abs(c.spec[k]);
			c.phase[k] = std::arg(c.spec[k]);
			if (c.mag[k] > floor && c.mag[k] > kRise3dB * c.prevMag[k])
			{
				++rising;
			}
		}
		return static_cast<float>(rising) / static_cast<float>(m_bins);
	}

	// Stereo-linked phase vocoder (see the class comment)
	void PitchShiftDSP::shift(double beta, bool reset)
	{
		const float floor = 1e-6f * static_cast<float>(m_anaLen * m_ch.size());
		const double hop = static_cast<double>(m_hop);
		const double binToOmega = kTwoPi / static_cast<double>(m_fftSize);
		const int bins = static_cast<int>(m_bins);
		auto& mr = m_magRef;

		std::fill(mr.begin(), mr.end(), 0.0f);
		for (auto& c : m_ch)
		{
			std::fill(c.outSpec.begin(), c.outSpec.end(), cpx(0.0f, 0.0f));
			for (int k = 0; k < bins; ++k)
			{
				mr[k] += c.mag[k];
			}
		}

		m_peaks.clear();
		for (int k = 1; k < bins - 1; ++k)
		{
			const float m = mr[k];
			if (m > floor && m > mr[k - 1] && m >= mr[k + 1] && (k < 2 || m >= mr[k - 2]) && (k + 2 >= bins || m > mr[k + 2]))
			{
				m_peaks.push_back(k);
			}
		}
		if (m_peaks.empty())
		{
			std::fill(m_delta.begin(), m_delta.end(), 0.0);
			return;
		}

		int start = 0;
		for (std::size_t i = 0; i < m_peaks.size(); ++i)
		{
			const int p = m_peaks[i];
			int end = bins - 1;
			if (i + 1 < m_peaks.size())
			{
				const int next = m_peaks[i + 1];
				end = p + 1;
				for (int k = p + 2; k < next; ++k)
				{
					if (mr[k] < mr[end])
					{
						end = k;
					}
				}
			}

			// instantaneous frequency from the louder channel at the peak
			const Channel* r = &m_ch[0];
			for (const auto& c : m_ch)
			{
				if (c.mag[p] > r->mag[p])
				{
					r = &c;
				}
			}
			const double omegaBin = binToOmega * p;
			const double omega = omegaBin + princarg(r->phase[p] - r->prevPhase[p] - omegaBin * hop) / hop;

			const long target = std::lround(beta * omega / binToOmega);
			const int d = static_cast<int>(target) - p;

			const double delta = reset ? 0.0 : princarg(m_prevDelta[p] + hop * (beta - 1.0) * omega);
			const float cr = static_cast<float>(std::cos(delta)), ci = static_cast<float>(std::sin(delta));

			for (int k = start; k <= end; ++k)
			{
				m_delta[k] = delta;
				const int t = k + d;
				if (t >= 0 && t < bins)
				{
					for (auto& c : m_ch)
					{
						const cpx x = c.spec[k];
						c.outSpec[t] += cpx(x.real() * cr - x.imag() * ci, x.real() * ci + x.imag() * cr);
					}
				}
			}
			start = end + 1;
		}
	}

	void PitchShiftDSP::processFrame(double beta, std::size_t end)
	{
		const std::size_t nch = m_ch.size();
		const std::size_t M = m_fftSize;
		const std::size_t N = m_anaLen;
		const std::size_t D = m_segLen;
		const std::size_t R = m_ringLen;
		const std::size_t inBase = (end % R + R - N) % R; // slot of time end - N (R >= N)
		const std::size_t outBase = end % D;               // slot of time end - D

		// After a transient: the analysis window ramps in from the attack (rampStart .. cut, relative
		// to frame sample 0 = time end - N), so later frames do not see the attack. Only once the
		// ramp has left the newest D samples: the synthesis segment always keeps the full window.
		std::size_t rampStart = 0, cut = 0;
		if (m_cutActive)
		{
			const std::size_t rampEnd = m_onsetTime + D / 4;
			if (m_onsetTime + N <= end)
			{
				m_cutActive = false; // the attack has left the window
			}
			else if (rampEnd + D <= end) // ramp end at or before frame sample N - D
			{
				rampStart = m_onsetTime + N - end;
				cut = rampEnd + N - end;
			}
		}

		// 1. analysis: two channels per complex FFT
		for (std::size_t c0 = 0; c0 < nch; c0 += 2)
		{
			Channel& a = m_ch[c0];
			Channel* b = (c0 + 1 < nch) ? &m_ch[c0 + 1] : nullptr;
			std::fill(m_fftBuf.begin(), m_fftBuf.end(), cpx(0.0f, 0.0f));
			for (std::size_t i = 0; i < N; ++i)
			{
				const std::size_t slot = (inBase + i) % R;
				const std::size_t idx = (i + M - m_centre) % M; // zero-phase: window peak at index 0
				float w = m_anaWin[i];
				if (i < cut)
				{
					w = (i < rampStart) ? 0.0f
										: w * static_cast<float>(0.5 - 0.5 * std::cos(kPi * static_cast<double>(i - rampStart) / static_cast<double>(cut - rampStart)));
				}
				m_fftBuf[idx] = cpx(a.in[slot] * w, b ? b->in[slot] * w : 0.0f);
			}
			fft(false);
			for (std::size_t k = 0; k < m_bins; ++k)
			{
				const cpx z = m_fftBuf[k];
				const cpx zc = std::conj(m_fftBuf[(M - k) % M]);
				a.spec[k] = (z + zc) * 0.5f;
				if (b)
				{
					b->spec[k] = (z - zc) * cpx(0.0f, -0.5f);
				}
			}
		}

		// 2. transient detection (joint for all channels, so they reset together)
		float score = 0.0f;
		for (auto& c : m_ch)
		{
			score = (std::max)(score, analyse(c));
		}
		// (not on a reset frame: the previous magnitudes are stale or zero)
		const bool transient = !m_resetPhases && score > kTransientThreshold && score > m_prevTransientScore;
		m_prevTransientScore = score;
		if (transient && end >= D)
		{
			m_onsetTime = findOnset(end);
			m_cutActive = true;
		}
		const bool reset = m_resetPhases || transient;
		m_resetPhases = false;

		// 3. phase vocoder (stereo-linked)
		shift(beta, reset);
		std::swap(m_delta, m_prevDelta);

		// 4. synthesis: two channels per complex inverse FFT, overlap-add
		for (std::size_t c0 = 0; c0 < nch; c0 += 2)
		{
			Channel& a = m_ch[c0];
			Channel* b = (c0 + 1 < nch) ? &m_ch[c0 + 1] : nullptr;
			const cpx zero(0.0f, 0.0f);
			m_fftBuf[0] = cpx(a.outSpec[0].real(), b ? b->outSpec[0].real() : 0.0f);
			m_fftBuf[M / 2] = cpx(a.outSpec[M / 2].real(), b ? b->outSpec[M / 2].real() : 0.0f);
			for (std::size_t k = 1; k < M / 2; ++k)
			{
				const cpx ya = a.outSpec[k];
				const cpx yb = b ? b->outSpec[k] : zero;
				m_fftBuf[k] = cpx(ya.real() - yb.imag(), ya.imag() + yb.real());      // Ya + j Yb
				m_fftBuf[M - k] = cpx(ya.real() + yb.imag(), -ya.imag() + yb.real()); // conj(Ya) + j conj(Yb)
			}
			fft(true);
			for (std::size_t i = N - D; i < N; ++i)
			{
				const std::size_t slot = (outBase + i - (N - D)) % D;
				const std::size_t idx = (i + M - m_centre) % M;
				const float w = m_synWin[i];
				a.out[slot] += m_fftBuf[idx].real() * w;
				if (b)
				{
					b->out[slot] += m_fftBuf[idx].imag() * w;
				}
			}
		}

		for (auto& c : m_ch)
		{
			std::swap(c.mag, c.prevMag);
			std::swap(c.phase, c.prevPhase);
		}
	}

	// RBJ band-pass, 0 dB peak gain
	PitchShiftDSP::Biquad PitchShiftDSP::bandPass(double fc, double q, double fs)
	{
		const double w0 = kTwoPi * fc / fs, alpha = std::sin(w0) / (2.0 * q), a0 = 1.0 + alpha;
		Biquad b;
		b.b0 = alpha / a0;
		b.b1 = 0.0;
		b.b2 = -alpha / a0;
		b.a1 = -2.0 * std::cos(w0) / a0;
		b.a2 = (1.0 - alpha) / a0;
		return b;
	}

	// input bands at fc / beta: where the output band's content came from
	void PitchShiftDSP::envDesign(double beta)
	{
		m_envBeta = beta;
		const double fs = static_cast<double>(m_info.sampleRateFloat);
		for (std::size_t b = 0; b < m_env.size(); ++b)
		{
			const double f = m_envFc[b] / beta;
			m_env[b].on = f >= 20.0 && f <= 0.45 * fs;
			if (m_env[b].on)
			{
				m_env[b].dry = bandPass(f, m_env[b].q, fs);
			}
		}
	}

	// full reset (clearState): input side too
	void PitchShiftDSP::envReset()
	{
		std::fill(m_envState.begin(), m_envState.end(), 0.0);
		for (auto& band : m_env)
		{
			std::fill(band.dRatio.begin(), band.dRatio.end(), 1.0f);
		}
		m_envDryFirst = true;
		envResetWet();
	}

	// output side only (resume: the input side keeps running while idle)
	void PitchShiftDSP::envResetWet()
	{
		const std::size_t nch = m_ch.size();
		for (std::size_t b = 0; b < m_env.size(); ++b)
		{
			m_env[b].gain = 1.0;
			for (std::size_t c = 0; c < nch && !m_envState.empty(); ++c)
			{
				double* st = &m_envState[(b * nch + c) * 8];
				st[0] = st[1] = st[4] = st[5] = 0.0;
			}
		}
		m_envWetFirst = true;
		m_envWarm = 0;
	}

	// Envelope follower: fast (attack, peak hold, release) and slow; returns the shape fast / slow.
	// `first`: start both at the current value (no onset after a reset).
	double PitchShiftDSP::envFollow(const EnvBand& band, double& fast, double& slow, std::size_t& hold, double a, bool first) const
	{
		if (first)
		{
			fast = slow = a;
			hold = band.holdLen;
		}
		else if (a > fast)
		{
			fast += band.ka * (a - fast);
			hold = band.holdLen;
		}
		else if (hold > 0)
		{
			--hold;
		}
		else
		{
			fast += band.kr * (a - fast);
		}
		slow += m_envKs * (fast - slow);
		fast = flushTiny(fast);
		slow = flushTiny(slow);
		return (fast + kEnvEps) / (slow + kEnvEps);
	}

	// One input frame. Runs always, also while idle: the output needs D - 1 frames of input history.
	void PitchShiftDSP::envDry(const float* dry)
	{
		const std::size_t nch = m_ch.size();
		const bool first = m_envDryFirst;
		m_envDryFirst = false;
		++m_envPos;
		for (std::size_t b = 0; b < m_env.size(); ++b)
		{
			EnvBand& band = m_env[b];
			double* st = &m_envState[b * nch * 8];
			double ad = 0.0;
			for (std::size_t c = 0; c < nch; ++c, st += 8)
			{
				const Biquad& q = band.dry;
				const double x = dry[c];
				const double y = q.b0 * x + st[2];
				st[2] = q.b1 * x - q.a1 * y + st[3];
				st[3] = q.b2 * x - q.a2 * y;
				// Teager-Kaiser energy y[n-1]^2 - y[n] y[n-2]: constant A^2 sin^2(w) for a sinusoid, so the
				// envelope has no ripple at 2 f (a rectifier's ripple would modulate the gains)
				ad += std::sqrt((std::max)(0.0, st[6] * st[6] - y * st[7]));
				st[7] = st[6];
				st[6] = flushTiny(y);
				st[2] = flushTiny(st[2]);
				st[3] = flushTiny(st[3]);
			}
			ad /= static_cast<double>(nch); // channel mean: the floor kEnvEps means the same for any count
			band.dRatio[m_envPos % band.dRatio.size()] = static_cast<float>(envFollow(band, band.dFast, band.dSlow, band.dHold, ad, first));
		}
	}

	// One output frame: wet[c] in/out
	void PitchShiftDSP::envWet(float* wet)
	{
		const std::size_t nch = m_ch.size();
		// after a resume: the envelopes follow the band-pass outputs directly while those settle,
		// then the correction fades in
		const double settle = kEnvSettleSec * static_cast<double>(m_info.sampleRateFloat);
		const double w = static_cast<double>(m_envWarm++);
		const bool first = m_envWetFirst || w < settle;
		m_envWetFirst = false;
		const double strength = std::clamp((w - settle) / settle, 0.0, 1.0);
		double add[kEnvMaxChannels] = {};
		for (std::size_t b = 0; b < m_env.size(); ++b)
		{
			EnvBand& band = m_env[b];
			double* st = &m_envState[b * nch * 8];
			double aw = 0.0;
			for (std::size_t c = 0; c < nch; ++c, st += 8)
			{
				const Biquad& q = band.wet;
				const double x = wet[c];
				const double y = q.b0 * x + st[0];
				st[0] = q.b1 * x - q.a1 * y + st[1];
				st[1] = q.b2 * x - q.a2 * y;
				m_envBp[c] = y;
				aw += std::sqrt((std::max)(0.0, st[4] * st[4] - y * st[5]));
				st[5] = st[4];
				st[4] = flushTiny(y);
				st[0] = flushTiny(st[0]);
				st[1] = flushTiny(st[1]);
			}
			aw /= static_cast<double>(nch);
			const double rw = envFollow(band, band.wFast, band.wSlow, band.wHold, aw, first);
			const double rd = band.dRatio[(m_envPos + 1) % band.dRatio.size()]; // written D - 1 - look-ahead frames ago
			const double target = band.on ? std::clamp(rd / rw, m_envGainMin, m_envGainMax) : 1.0;
			band.gain += m_envKg * (target - band.gain);
			const double g = 1.0 + strength * (band.gain - 1.0);
			for (std::size_t c = 0; c < nch; ++c)
			{
				add[c] += (g - 1.0) * m_envBp[c];
			}
		}
		for (std::size_t c = 0; c < nch; ++c)
		{
			wet[c] = static_cast<float>(wet[c] + add[c]);
		}
	}

	void PitchShiftDSP::process(float* pData, std::size_t dataSize, bool bypass, const PitchShiftDSPParams& params)
	{
		if (m_info.isUnsupported)
		{
			return;
		}
		if (bypass)
		{
			m_wasBypassed = true;
			return;
		}
		if (m_wasBypassed)
		{
			// the input history is stale after a bypass
			clearState();
			m_wasBypassed = false;
		}

		const std::size_t nch = m_info.numChannels;
		assert(dataSize % nch == 0);
		const std::size_t numFrames = dataSize / nch;
		const bool env = nch <= kEnvMaxChannels;

		const float mix = params.mix;
		const double beta = std::pow(2.0, static_cast<double>(params.pitch) / 12.0);
		// Nothing is computed while the wet signal is unused; resume() catches up when it is used again
		const bool active = params.pitch != 0.0f && mix != 0.0f;
		if (beta != m_envBeta)
		{
			envDesign(beta);
		}

		for (std::size_t f = 0; f < numFrames; ++f, pData += nch)
		{
			for (std::size_t ch = 0; ch < nch; ++ch)
			{
				m_ch[ch].in[m_time % m_ringLen] = pData[ch];
			}
			if (env)
			{
				envDry(pData);
			}
			++m_time;
			const bool due = ++m_hopCount == m_hop;
			if (due)
			{
				m_hopCount = 0;
			}

			if (!active)
			{
				m_idle = true;
				continue; // dry passes through unchanged
			}
			if (m_idle)
			{
				resume(beta);
			}
			else if (due)
			{
				processFrame(beta, m_time);
			}

			// output for time m_time - D is complete: no later frame reaches back that far
			const std::size_t slot = m_time % m_segLen;
			float wet[kEnvMaxChannels];
			for (std::size_t ch = 0; ch < nch; ++ch)
			{
				const float w = m_ch[ch].out[slot];
				m_ch[ch].out[slot] = 0.0f;
				if (env)
				{
					wet[ch] = w;
				}
				else
				{
					pData[ch] = w * mix + pData[ch] * (1.0f - mix);
				}
			}
			if (env)
			{
				envWet(wet);
				for (std::size_t ch = 0; ch < nch; ++ch)
				{
					pData[ch] = wet[ch] * mix + pData[ch] * (1.0f - mix);
				}
			}
		}
	}

	// Leaving idle: compute every hop-grid frame that still contributes to pending output, i.e. those
	// ending after time m_time - D, from the input history (the ring holds N + D samples).
	void PitchShiftDSP::resume(double beta)
	{
		m_idle = false;
		envResetWet();
		for (auto& c : m_ch)
		{
			std::fill(c.out.begin(), c.out.end(), 0.0f);
		}
		m_prevTransientScore = 0.0f;
		m_cutActive = false;
		m_resetPhases = true;

		const std::size_t lastEnd = m_time - m_hopCount; // most recent hop-grid frame end (<= m_time)
		std::size_t first = lastEnd;
		while (first >= m_hop && first - m_hop + m_segLen > m_time) // frame ending at first - hop still contributes
		{
			first -= m_hop;
		}
		for (std::size_t end = first; end <= lastEnd; end += m_hop)
		{
			processFrame(beta, end);
		}
	}

	void PitchShiftDSP::updateParams(const PitchShiftDSPParams&)
	{
	}
}
