#pragma once
#include "ksmaudio/AudioEffect/AudioEffect.hpp"
#include "ksmaudio/AudioEffect/Params/PitchShiftParams.hpp"
#include <complex>
#include <vector>
#include <cstddef>
#include <cstdint>

namespace ksmaudio::AudioEffect
{
	// Low-delay phase-vocoder pitch shifter with transient envelope correction.
	//
	// Analysis/synthesis (asymmetric windows, Mauler & Martin 2007): the analysis window is N long
	// (a long sqrt-Hann rise over the past, a short sqrt-Hann fall over the newest D/2 samples); the
	// synthesis window covers only the newest D samples, and analysis * synthesis = Hann(D), which
	// overlap-adds to a constant at hop H = D/4. Frequency resolution comes from N, the delay only
	// from D: wet delay = D - 1 frames. D = 700 * sampleRateScale, the default chunk size of the
	// previous time-domain shifter (~16 ms); N ~ 85 ms.
	//
	// Per hop:
	//   1. FFT of the windowed last N input samples. Two channels share one complex FFT (L + jR).
	//   2. Peak picking on the sum of the channels' magnitudes; each peak owns the bins up to the
	//      magnitude minimum towards the next peak.
	//   3. Stereo-linked phase vocoder: each region gets one phase rotation Delta and one bin shift,
	//      applied to every channel. Output phase of channel c: phi_c + Delta, with
	//      Delta(u) = Delta(u-1) + H * (beta - 1) * omega_p (mod 2 pi), omega_p the instantaneous
	//      frequency of the peak (louder channel). This is the phase advance H * beta * omega_p of a
	//      phase vocoder with Delta constant over a region (identity phase locking, Laroche & Dolson
	//      1999). Every bin keeps its inter-channel level ratio and phase difference, so the stereo
	//      image is preserved.
	//   4. The region is moved to the bin nearest beta * omega_p: pitch shifting in the frequency
	//      domain, no resampler, beta may change every hop; partials pushed above Nyquist are dropped.
	//   5. Transients (a large fraction of bins rising by more than 3 dB): phases are reset to the
	//      analysis phases, and for the following frames the analysis window is cut before the attack
	//      (with a short ramp) until the attack leaves it, so the long window does not smear the attack
	//      into a tail. The newest D samples are never cut, so reconstruction stays exact.
	//   6. Inverse FFT, synthesis window on the newest D samples, overlap-add.
	//
	// Envelope correction (per sample, after the overlap-add): a constant-Q band-pass bank on the
	// output (3 bands per octave, 150 Hz to 16 kHz) and the same bands of the input at fc / beta, where
	// the output's content came from. Per band, linked over the channels (channel mean):
	//   envelope: Teager-Kaiser energy (no ripple at 2 f on tones), fast attack, peak hold (fills the
	//   nulls of beating partials, which beat beta times faster at the output), release; attack, hold
	//   and release last at least kEnvMinCycles periods of fc (slower in the low and mid bands);
	//   shape: fast envelope / slow envelope (level offsets of the vocoder do not matter);
	//   gain: input shape (delayed to line up with the output, minus a small look-ahead) / output
	//   shape, clamped, smoothed, applied as y += (gain - 1) * band(y): all gains 1 = unchanged.
	// It cuts output energy the input did not have at that moment (pre-echo, smeared tails) and
	// lifts sharper attacks a little. It needs only envelopes of the input, no added latency.
	//
	// Nothing is computed while the wet signal is unused (mix = 0 or pitch = 0), except the input
	// side of the envelope correction. On resuming, the frames that contribute to the pending output
	// are computed at once from the input history, so the wet signal is complete from the first sample.
	// chunkSize and overlap are not used.
	class PitchShiftDSP
	{
	private:
		using cpx = std::complex<float>;

		struct Channel
		{
			std::vector<float> in;           // input ring (N + D), slot = time % (N + D)
			std::vector<float> out;          // overlap-add ring (D), slot = time % D
			std::vector<float> mag, prevMag; // |X| per bin
			std::vector<float> phase, prevPhase;
			std::vector<cpx> spec;    // analysis spectrum
			std::vector<cpx> outSpec; // shifted spectrum
		};

		// biquad coefficients (TDF-II)
		struct Biquad
		{
			double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
		};

		// envelope correction band
		struct EnvBand
		{
			Biquad wet, dry; // band-pass at fc (output) and fc / beta (input)
			double q = 1.0;
			bool on = false; // false: the input band is out of range for this beta
			double ka = 0.0, kr = 0.0; // envelope attack / release coefficients
			std::size_t holdLen = 0;   // peak hold (frames)
			double wFast = 0.0, wSlow = 0.0, dFast = 0.0, dSlow = 0.0, gain = 1.0;
			std::size_t wHold = 0, dHold = 0;
			std::vector<float> dRatio; // input shape, delayed to line up with the output
		};

		const DSPCommonInfo m_info;
		std::size_t m_anaLen = 0;  // N: analysis window length
		std::size_t m_segLen = 0;  // D: synthesis segment (newest samples); delay = D - 1
		std::size_t m_hop = 0;     // H
		std::size_t m_fftSize = 0; // >= N
		std::size_t m_bins = 0;    // fftSize/2 + 1
		std::size_t m_centre = 0;  // analysis window peak (zero-phase reference)
		std::size_t m_ringLen = 0; // N + D: enough history to catch up when resuming
		std::size_t m_time = 0;    // frames received since the last reset (= newest time + 1)
		std::size_t m_hopCount = 0;
		float m_prevTransientScore = 0.0f;
		std::size_t m_onsetTime = 0; // last detected attack; later frames ramp in from here
		bool m_cutActive = false;
		bool m_resetPhases = true; // next frame starts from the analysis phases
		bool m_wasBypassed = true;
		bool m_idle = true; // no frames are computed while the wet signal is unused

		std::vector<float> m_anaWin, m_synWin; // m_synWin already includes the OLA and 1/fftSize scale
		std::vector<cpx> m_fftBuf;
		std::vector<cpx> m_twiddle;
		std::vector<std::uint32_t> m_bitrev;
		std::vector<int> m_peaks;
		std::vector<float> m_magRef;              // sum of the channels' magnitudes
		std::vector<double> m_delta, m_prevDelta; // phase rotation per bin (constant over a region)
		std::vector<Channel> m_ch;

		std::vector<EnvBand> m_env;
		std::vector<double> m_envFc;
		std::vector<double> m_envState; // [band][channel][wet z1, z2, dry z1, z2, wet y1, y2, dry y1, y2]
		std::vector<double> m_envBp;    // [channel] scratch: this band's output band-pass
		std::size_t m_envPos = 0;       // input frames since the last reset (ring position)
		std::size_t m_envWarm = 0;      // output frames since the last (output) reset
		bool m_envDryFirst = true, m_envWetFirst = true;
		double m_envBeta = 0.0;
		double m_envKs = 0.0; // slow envelope coefficient
		double m_envKg = 0.0; // gain smoothing coefficient
		double m_envGainMin = 1.0, m_envGainMax = 1.0;

		void clearState();
		std::size_t findOnset(std::size_t end) const;
		void fft(bool inverse);
		void resume(double beta);
		void processFrame(double beta, std::size_t end);
		float analyse(Channel& c);
		void shift(double beta, bool reset);

		static Biquad bandPass(double fc, double q, double fs);
		void envDesign(double beta);
		void envReset();
		void envResetWet();
		double envFollow(const EnvBand& band, double& fast, double& slow, std::size_t& hold, double a, bool first) const;
		void envDry(const float* dry);
		void envWet(float* wet);

	public:
		explicit PitchShiftDSP(const DSPCommonInfo& info);

		void process(float* pData, std::size_t dataSize, bool bypass, const PitchShiftDSPParams& params);

		void updateParams(const PitchShiftDSPParams& params);

		// Delay of the wet signal in frames
		std::size_t latencyFrames() const
		{
			return m_segLen - 1;
		}
	};
}
