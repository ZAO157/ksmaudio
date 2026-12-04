#pragma once
// Symmetric stereo partitioned convolution reverb (Claude, for the DLAY reverb's IR mode). Real-time safe: everything
// is allocated in Build() / attach(); process() does no allocation and no locking.
//
// IR: the response to a left input, h_LL and h_LR; the right input is assumed to be its mirror (h_RR = h_LL,
// h_RL = h_LR). Then mid and side are independent: (L + R) / 2 convolves with h_LL + h_LR, (L - R) / 2 with
// h_LL - h_LR, and L = M + S, R = M - S: two mono convolutions instead of four. Sample 0 = the dry tap (applied as a
// gain, no latency), samples
// 1 .. kBlockA - 1 must be silent (the reverb's pre-delay; Pro-R 2 renders start 6-11 ms after the dry), the rest is
// convolved with no added latency:
//   level A: FFT blocks of kBlockA (256) for IR samples [kBlockA, kBlockB)
//   level B: FFT blocks of kBlockB (4096) for IR samples [kBlockB, end); its multiply-adds are spread over the 16
//            level-A steps of each block, so no callback carries a 4096-block burst
// Overlap-save; each level computes the next block's output at the end of the current one (its first partition is
// skipped, so its output is never late). The two real inputs share one complex FFT (M + iS); the two outputs share
// one inverse FFT (Y_M + i Y_S).
#include <vector>
#include <complex>
#include <cmath>
#include <cstddef>
#include <algorithm>
#include <memory>

namespace ksmaudio::AudioEffect::detail
{
	class Fft // radix-2 complex FFT, in place
	{
		std::size_t m_n = 0;
		std::vector<std::complex<float>> m_tw;
		std::vector<std::size_t> m_rev;

	public:
		void init(std::size_t n)
		{
			m_n = n;
			m_tw.resize(n / 2);
			for (std::size_t k = 0; k < n / 2; ++k)
			{
				const double a = -2.0 * 3.14159265358979323846 * static_cast<double>(k) / static_cast<double>(n);
				m_tw[k] = { static_cast<float>(std::cos(a)), static_cast<float>(std::sin(a)) };
			}
			m_rev.resize(n);
			std::size_t bits = 0;
			while ((std::size_t{ 1 } << bits) < n)
			{
				++bits;
			}
			for (std::size_t i = 0; i < n; ++i)
			{
				std::size_t r = 0;
				for (std::size_t b = 0; b < bits; ++b)
				{
					r |= ((i >> b) & 1) << (bits - 1 - b);
				}
				m_rev[i] = r;
			}
		}
		std::size_t size() const
		{
			return m_n;
		}
		void run(std::complex<float>* x, bool inverse) const
		{
			const std::size_t n = m_n;
			for (std::size_t i = 0; i < n; ++i)
			{
				if (i < m_rev[i])
				{
					std::swap(x[i], x[m_rev[i]]);
				}
			}
			for (std::size_t len = 2; len <= n; len <<= 1)
			{
				const std::size_t half = len / 2, step = n / len;
				for (std::size_t i = 0; i < n; i += len)
				{
					for (std::size_t j = 0; j < half; ++j)
					{
						std::complex<float> w = m_tw[j * step];
						if (inverse)
						{
							w = std::conj(w);
						}
						const std::complex<float> u = x[i + j], v = x[i + j + half] * w;
						x[i + j] = u + v;
						x[i + j + half] = u - v;
					}
				}
			}
		}
	};

	// The IR's spectra, built once and shared by every Convolver that plays it (read-only after Build)
	struct ConvolverIr
	{
		using C = std::complex<float>;
		struct Spec
		{
			std::size_t B = 0, P = 0;
			std::vector<C> H; // [p][2][B + 1]: mid (LL + LR), side (LL - LR); partition 0 unused
		};
		Spec a, b;
		float dry[2] = { 0, 0 }; // mid, side
		bool useB = false;
		std::size_t length = 0;
	};

	class Convolver
	{
	public:
		static constexpr std::size_t kBlockA = 256, kBlockB = 4096;

	private:
		using C = std::complex<float>;
		struct Level
		{
			std::size_t B = 0, N = 0, bins = 0, P = 0; // block, FFT size, N/2+1, partitions (index 1..P-1 used)
			Fft fft;
			const C* H = nullptr;     // shared spectra: [p][2][bins]: mid, side
			std::vector<C> X;         // FDL: [slot][2][bins] (mid, side), P slots
			std::size_t newest = 0;   // slot of the newest block
			std::vector<float> win;   // [2][N] input window
			std::vector<C> work;      // N
			std::vector<C> acc;       // [2][bins] accumulated Y for the next block
			std::vector<float> out;   // [2][B] output of the current block
			std::size_t pos = 0;      // samples into the current block
			std::size_t nextP = 2;    // level B: next partition to accumulate

			void init(std::size_t block, std::size_t partitions)
			{
				B = block;
				N = 2 * block;
				bins = block + 1;
				P = partitions;
				fft.init(N);
				X.assign(P * 2 * bins, C{});
				win.assign(2 * N, 0.0f);
				work.assign(N, C{});
				acc.assign(2 * bins, C{});
				out.assign(2 * B, 0.0f);
				newest = 0;
				pos = 0;
				nextP = 2;
			}
			const C* Hp(std::size_t p, std::size_t k) const
			{
				return H + (p * 2 + k) * bins;
			}
			C* Xs(std::size_t slot, std::size_t ch)
			{
				return X.data() + (slot * 2 + ch) * bins;
			}
			// FFT of two real length-N signals packed as a + ib -> two half spectra
			void fft2(const float* a, const float* b, C* A, C* Bs)
			{
				for (std::size_t i = 0; i < N; ++i)
				{
					work[i] = { a[i], b ? b[i] : 0.0f };
				}
				fft.run(work.data(), false);
				for (std::size_t k = 0; k < bins; ++k)
				{
					const C z = work[k], zc = std::conj(work[(N - k) % N]);
					A[k] = 0.5f * (z + zc);
					if (Bs)
					{
						Bs[k] = C{ 0.0f, -0.5f } * (z - zc);
					}
				}
			}
			// adds X_{k+1-p} H_p for the next block (k = the current block); lag = how far X_{k+1-p} is behind the
			// newest stored spectrum: p - 2 while block k is still running (newest = X_{k-1}), p - 1 after endBlock
			// stored X_k
			void macPartition(std::size_t p, std::size_t lag)
			{
				const std::size_t slot = (newest + P - lag % P) % P;
				const C* xm = Xs(slot, 0);
				const C* xs = Xs(slot, 1);
				const C* hm = Hp(p, 0);
				const C* hs = Hp(p, 1);
				C* ym = acc.data();
				C* ys = acc.data() + bins;
				for (std::size_t k = 0; k < bins; ++k)
				{
					ym[k] += xm[k] * hm[k];
					ys[k] += xs[k] * hs[k];
				}
			}
			// end of a block: FFT the window into a new FDL slot, add partition 1, inverse FFT -> next block's output
			void endBlock()
			{
				newest = (newest + 1) % P;
				fft2(win.data(), win.data() + N, Xs(newest, 0), Xs(newest, 1));
				if (P > 1)
				{
					macPartition(1, 0);
				}
				const C* yl = acc.data();
				const C* yr = acc.data() + bins;
				for (std::size_t k = 0; k < bins; ++k)
				{
					work[k] = yl[k] + C{ 0.0f, 1.0f } * yr[k];
				}
				for (std::size_t k = 1; k < bins - 1; ++k)
				{
					work[N - k] = std::conj(yl[k]) + C{ 0.0f, 1.0f } * std::conj(yr[k]);
				}
				fft.run(work.data(), true);
				const float s = 1.0f / static_cast<float>(N);
				for (std::size_t i = 0; i < B; ++i)
				{
					out[i] = work[B + i].real() * s;
					out[B + i] = work[B + i].imag() * s;
				}
				std::fill(acc.begin(), acc.end(), C{});
				// slide the window
				for (std::size_t c = 0; c < 2; ++c)
				{
					std::copy(win.begin() + c * N + B, win.begin() + c * N + N, win.begin() + c * N);
				}
				pos = 0;
				nextP = 2;
			}
		};

		Level m_a, m_b;
		float m_dry[2] = { 0, 0 }; // mid, side
		bool m_loaded = false, m_useB = false;

		std::shared_ptr<const ConvolverIr> m_ir;

		static void buildSpec(ConvolverIr::Spec& sp, std::size_t block, std::size_t from, std::size_t to, const std::vector<float>& ll, const std::vector<float>& lr, std::size_t len)
		{
			const std::size_t parts = (std::max<std::size_t>)(1, (to > from ? (to - from + block - 1) / block : 0) + 1);
			sp.B = block;
			sp.P = parts;
			sp.H.assign(parts * 2 * (block + 1), C{});
			Level tmp; // only for its FFT helpers
			tmp.B = block;
			tmp.N = 2 * block;
			tmp.bins = block + 1;
			tmp.fft.init(tmp.N);
			tmp.work.assign(tmp.N, C{});
			std::vector<float> a(tmp.N), b(tmp.N);
			for (std::size_t p = 1; p < parts; ++p)
			{
				std::fill(a.begin(), a.end(), 0.0f);
				std::fill(b.begin(), b.end(), 0.0f);
				for (std::size_t i = 0; i < block; ++i)
				{
					const std::size_t n = p * block + i; // IR sample of this partition (partition 0 skipped)
					if (n >= from && n < to && n < len)
					{
						a[i] = ll[n] + lr[n]; // mid
						b[i] = ll[n] - lr[n]; // side
					}
				}
				tmp.fft2(a.data(), b.data(), sp.H.data() + (p * 2) * (block + 1), sp.H.data() + (p * 2 + 1) * (block + 1));
			}
		}

		static void attachLevel(Level& lv, const ConvolverIr::Spec& sp)
		{
			lv.init(sp.B, sp.P);
			lv.H = sp.H.data();
		}

	public:
		// ll, lr = the left input's response at the output rate, sample 0 = dry (samples 1 .. kBlockA - 1 are ignored:
		// the pre-delay must be at least that long). Builds the shared spectra; allocates (not on the audio thread).
		static std::shared_ptr<const ConvolverIr> Build(const std::vector<float>& ll, const std::vector<float>& lr)
		{
			auto out = std::make_shared<ConvolverIr>();
			const std::size_t len = (std::min)(ll.size(), lr.size());
			out->length = len;
			out->dry[0] = len ? ll[0] + lr[0] : 0.0f;
			out->dry[1] = len ? ll[0] - lr[0] : 0.0f;
			buildSpec(out->a, kBlockA, kBlockA, (std::min)(len, kBlockB), ll, lr, len);
			out->useB = len > kBlockB;
			if (out->useB)
			{
				buildSpec(out->b, kBlockB, kBlockB, len, ll, lr, len);
			}
			return out;
		}

		// Plays a shared IR: allocates this instance's state (not on the audio thread)
		void attach(std::shared_ptr<const ConvolverIr> ir)
		{
			m_ir = std::move(ir);
			if (!m_ir)
			{
				m_loaded = false;
				return;
			}
			m_dry[0] = m_ir->dry[0];
			m_dry[1] = m_ir->dry[1];
			attachLevel(m_a, m_ir->a);
			m_useB = m_ir->useB;
			if (m_useB)
			{
				attachLevel(m_b, m_ir->b);
			}
			m_loaded = true;
		}

		// Convenience: Build + attach
		void load(const std::vector<float>& ll, const std::vector<float>& lr)
		{
			attach(Build(ll, lr));
		}

		bool loaded() const
		{
			return m_loaded;
		}

		void clear()
		{
			for (Level* lv : { &m_a, &m_b })
			{
				std::fill(lv->X.begin(), lv->X.end(), C{});
				std::fill(lv->win.begin(), lv->win.end(), 0.0f);
				std::fill(lv->acc.begin(), lv->acc.end(), C{});
				std::fill(lv->out.begin(), lv->out.end(), 0.0f);
				lv->pos = 0;
				lv->nextP = 2;
			}
		}

		// One stereo frame: dry tap + convolved tail
		void process(float inL, float inR, float& outL, float& outR)
		{
			Level& a = m_a;
			const float inM = 0.5f * (inL + inR), inS = 0.5f * (inL - inR);
			float yM = m_dry[0] * inM + a.out[a.pos];
			float yS = m_dry[1] * inS + a.out[a.B + a.pos];
			a.win[a.B + a.pos] = inM;
			a.win[a.N + a.B + a.pos] = inS;
			if (m_useB)
			{
				Level& b = m_b;
				yM += b.out[b.pos];
				yS += b.out[b.B + b.pos];
				b.win[b.B + b.pos] = inM;
				b.win[b.N + b.B + b.pos] = inS;
				++b.pos;
			}
			outL = yM + yS;
			outR = yM - yS;
			if (++a.pos == a.B)
			{
				for (std::size_t p = 2; p < a.P; ++p)
				{
					a.macPartition(p, p - 2);
				}
				a.endBlock();
				if (m_useB)
				{
					Level& b = m_b;
					if (b.pos == b.B)
					{
						while (b.nextP < b.P)
						{
							b.macPartition(b.nextP, b.nextP - 2);
							++b.nextP;
						}
						b.endBlock();
					}
					else
					{
						// spread partitions 2 .. P-1 over the kBlockB / kBlockA steps of this block
						const std::size_t steps = kBlockB / kBlockA;
						const std::size_t step = b.pos / kBlockA; // 1 .. steps-1
						const std::size_t target = 2 + (b.P > 2 ? (b.P - 2) * step / steps : 0);
						while (b.nextP < target)
						{
							b.macPartition(b.nextP, b.nextP - 2);
							++b.nextP;
						}
					}
				}
			}
		}
	};
}
