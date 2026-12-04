#pragma once
// Fast samples (Claude, 2026-11-30; KSM_LAZER_FAST_SE, see LazerTiming.hpp): a sample voice mixer rendered inside
// the device mix (non-ASIO), so sound effects start on an exact output frame instead of "at the next BASS update after
// the game frame that played them".
//
// Threads: one or more producer threads (the game thread) call the public API; one audio thread calls render().
// render() does no allocation, no locking and no system calls besides reading the clock it is given.
//
// Timing:
//   - playAt(t): t is the steady_clock time at which the sound should be heard. The mixer keeps a frame clock,
//     "frame rendered at time t", from its own callbacks: frame - rate * time over the last kClockWindow callbacks,
//     upper 85th percentile (a device asks for data when it has room, so callbacks are on time or late, never early:
//     the upper end is the on-time timeline, the percentile keeps a single odd call from moving it), and starts the
//     voice on the frame
//     frameAt(t - outputLatency). outputLatency is the time from rendering to hearing; it is set by the backend.
//   - playAtFrame(f): a frame of the mixer's own counter.
//   - play(): as soon as possible (first frame of the next render call).
//   A start frame that has already been rendered starts the voice at the next render instead (counted as late).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace ksmaudio::detail
{
	// Interleaved float PCM at the mixer's rate and channel count
	struct FastPcm
	{
		std::vector<float> data;
		std::uint32_t frames = 0;
	};

	// Band-limited resampling and channel mapping, for load time (allocates). src: interleaved, srcChannels.
	// Mono goes to every output channel; otherwise channel c goes to channel c (extra output channels stay silent,
	// extra input channels are dropped).
	inline std::unique_ptr<FastPcm> MakeFastPcm(const float* src, std::size_t srcFrames, int srcChannels, double srcRate, int dstChannels, double dstRate)
	{
		auto pcm = std::make_unique<FastPcm>();
		if (!src || srcFrames == 0 || srcChannels <= 0 || dstChannels <= 0 || srcRate <= 0 || dstRate <= 0)
		{
			return pcm;
		}
		auto mapChannel = [&](int dc) { return srcChannels == 1 ? 0 : (dc < srcChannels ? dc : -1); };
		if (srcRate == dstRate)
		{
			pcm->frames = static_cast<std::uint32_t>(srcFrames);
			pcm->data.assign(srcFrames * dstChannels, 0.0f);
			for (std::size_t i = 0; i < srcFrames; ++i)
			{
				for (int c = 0; c < dstChannels; ++c)
				{
					const int sc = mapChannel(c);
					if (sc >= 0)
					{
						pcm->data[i * dstChannels + c] = src[i * srcChannels + sc];
					}
				}
			}
			return pcm;
		}
		// Kaiser-windowed sinc, +-24 zero crossings at the lower of the two rates
		const double ratio = dstRate / srcRate, cutoff = (std::min)(1.0, ratio) * 0.95;
		constexpr int kHalf = 24;
		constexpr double kBeta = 8.6, kPi = 3.14159265358979323846;
		auto bessel0 = [](double v) { double s = 1, t = 1; for (int k = 1; k < 40; ++k) { t *= (v / (2 * k)) * (v / (2 * k)); s += t; } return s; };
		const double ib = 1.0 / bessel0(kBeta);
		const double reach = kHalf / cutoff; // input samples on each side
		const std::size_t frames = static_cast<std::size_t>(std::ceil(srcFrames * ratio));
		pcm->frames = static_cast<std::uint32_t>(frames);
		pcm->data.assign(frames * dstChannels, 0.0f);
		std::vector<double> acc(srcChannels);
		for (std::size_t i = 0; i < frames; ++i)
		{
			const double t = i / ratio;
			const long lo = static_cast<long>(std::ceil(t - reach)), hi = static_cast<long>(std::floor(t + reach));
			std::fill(acc.begin(), acc.end(), 0.0);
			for (long k = (std::max)(lo, 0L); k <= hi && k < static_cast<long>(srcFrames); ++k)
			{
				const double x = (t - k) * cutoff;
				const double sinc = x == 0 ? 1.0 : std::sin(kPi * x) / (kPi * x);
				const double r = x / kHalf;
				const double w = (std::abs(r) >= 1 ? 0.0 : bessel0(kBeta * std::sqrt(1 - r * r)) * ib) * sinc * cutoff;
				for (int c = 0; c < srcChannels; ++c)
				{
					acc[c] += src[k * srcChannels + c] * w;
				}
			}
			for (int c = 0; c < dstChannels; ++c)
			{
				const int sc = mapChannel(c);
				if (sc >= 0)
				{
					pcm->data[i * dstChannels + c] = static_cast<float>(acc[sc]);
				}
			}
		}
		return pcm;
	}

	class FastSampleMixer
	{
	public:
		static constexpr int kMaxSlots = 1024;
		static constexpr int kMaxVoices = 64;
		static constexpr std::size_t kQueueSize = 1024; // power of two
		static constexpr int kMaxPending = 512;
		static constexpr int kClockWindow = 33;          // callbacks in the clock median
		using TimePoint = std::chrono::steady_clock::time_point;

	private:
		enum class EventType : std::uint8_t
		{
			kPlayAsap,
			kPlayAtTime,
			kPlayAtFrame,
			kStop,          // one slot: voices and pending starts
			kCancelPending, // every pending start
			kStopAll,       // every voice and pending start
			kRelease,       // one slot, then acknowledge
		};
		struct Event
		{
			EventType type = EventType::kPlayAsap;
			int slot = -1;
			float volume = 1.0f;
			std::int64_t when = 0; // ns since the steady_clock epoch, or a frame
			std::uint64_t seq = 0;
		};
		struct Slot
		{
			std::atomic<const FastPcm*> pcm{ nullptr }; // written by the producer before any event for it
			std::atomic<int> maxPolyphony{ 1 };
		};
		struct Pending
		{
			int slot = -1;
			float volume = 1.0f;
			std::uint64_t frame = 0;
			std::int64_t timeNs = 0;
			bool byTime = false;
		};
		struct Voice
		{
			const FastPcm* pcm = nullptr;
			int slot = -1;
			float volume = 0.0f;
			std::uint32_t pos = 0;
			std::uint64_t startFrame = 0;
		};

		// producer side
		std::mutex m_producerMutex;
		std::uint64_t m_nextSeq = 1;
		std::vector<std::unique_ptr<FastPcm>> m_owned = std::vector<std::unique_ptr<FastPcm>>(kMaxSlots);
		std::vector<std::uint64_t> m_releaseSeq = std::vector<std::uint64_t>(kMaxSlots, 0); // 0 = not retiring
		std::vector<bool> m_used = std::vector<bool>(kMaxSlots, false);

		// shared
		Slot m_slots[kMaxSlots];
		Event m_queue[kQueueSize];
		std::atomic<std::size_t> m_head{ 0 }, m_tail{ 0 }; // producer writes head, consumer writes tail
		std::atomic<std::uint64_t> m_processedSeq{ 0 };
		std::atomic<bool> m_running{ false };
		std::atomic<double> m_rate{ 48000.0 };
		std::atomic<int> m_channels{ 2 };
		std::atomic<std::int64_t> m_outputLatencyNs{ 0 };
		std::atomic<float> m_gain{ 1.0f };
		std::atomic<double> m_clockOffset{ 0.0 }; // frame = offset + rate * (steady_clock seconds since its epoch)
		std::atomic<double> m_periodSec{ 0.0 };
		std::atomic<bool> m_clockValid{ false };
		std::atomic<std::uint64_t> m_frameNow{ 0 }; // first frame of the next render
		std::atomic<std::uint64_t> m_late{ 0 }, m_dropped{ 0 }, m_started{ 0 };

		// consumer side
		Voice m_voices[kMaxVoices];
		Pending m_pending[kMaxPending];
		int m_numPending = 0;
		std::uint64_t m_frame = 0;
		double m_clockSamples[kClockWindow] = {};
		double m_periodSamples[kClockWindow] = {};
		int m_clockCount = 0, m_clockIndex = 0;

		static std::int64_t ToNs(TimePoint t)
		{
			return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
		}

		bool push(const Event& e)
		{
			const std::size_t head = m_head.load(std::memory_order_relaxed);
			if (head - m_tail.load(std::memory_order_acquire) >= kQueueSize)
			{
				m_dropped.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			m_queue[head & (kQueueSize - 1)] = e;
			m_head.store(head + 1, std::memory_order_release);
			return true;
		}

		bool pushLocked(Event e)
		{
			std::lock_guard lock(m_producerMutex);
			e.seq = m_nextSeq++;
			return push(e);
		}

		// ---- audio thread ----

		static double Quantile(const double* v, int n, double q, double* scratch)
		{
			std::copy(v, v + n, scratch);
			const int k = static_cast<int>(q * (n - 1) + 0.5);
			std::nth_element(scratch, scratch + k, scratch + n);
			return scratch[k];
		}

		void updateClock(std::int64_t nowNs, std::uint32_t frames)
		{
			const double rate = m_rate.load(std::memory_order_relaxed);
			const double t = nowNs * 1e-9; // seconds since the steady epoch: ~1e6 s * 48 kHz stays far inside double precision
			m_clockSamples[m_clockIndex] = static_cast<double>(m_frame) - rate * t;
			m_periodSamples[m_clockIndex] = frames / rate;
			m_clockIndex = (m_clockIndex + 1) % kClockWindow;
			m_clockCount = (std::min)(m_clockCount + 1, kClockWindow);
			double scratch[kClockWindow];
			m_clockOffset.store(Quantile(m_clockSamples, m_clockCount, 0.85, scratch), std::memory_order_relaxed);
			m_periodSec.store(Quantile(m_periodSamples, m_clockCount, 0.5, scratch), std::memory_order_relaxed);
			m_clockValid.store(true, std::memory_order_release);
		}

		double frameAtNsInternal(std::int64_t ns) const
		{
			const double rate = m_rate.load(std::memory_order_relaxed);
			return m_clockOffset.load(std::memory_order_relaxed) + rate * (ns * 1e-9);
		}

		void stopSlotVoices(int slot)
		{
			for (auto& v : m_voices)
			{
				if (v.pcm && (slot < 0 || v.slot == slot))
				{
					v.pcm = nullptr;
				}
			}
		}

		void dropPending(int slot)
		{
			int n = 0;
			for (int i = 0; i < m_numPending; ++i)
			{
				if (slot >= 0 && m_pending[i].slot != slot)
				{
					m_pending[n++] = m_pending[i];
				}
			}
			m_numPending = n;
		}

		void addPending(const Pending& p)
		{
			if (m_numPending >= kMaxPending)
			{
				m_dropped.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			m_pending[m_numPending++] = p;
		}

		void startVoice(int slot, float volume, std::uint64_t frame)
		{
			const FastPcm* pcm = m_slots[slot].pcm.load(std::memory_order_acquire);
			if (!pcm || pcm->frames == 0)
			{
				return;
			}
			// polyphony as BASS_SAMPLE_OVER_POS: a full slot restarts its longest-playing voice
			const int maxPoly = (std::max)(1, m_slots[slot].maxPolyphony.load(std::memory_order_relaxed));
			int count = 0, oldestOfSlot = -1, freeVoice = -1, oldest = -1;
			for (int i = 0; i < kMaxVoices; ++i)
			{
				const Voice& v = m_voices[i];
				if (!v.pcm)
				{
					if (freeVoice < 0)
					{
						freeVoice = i;
					}
					continue;
				}
				if (oldest < 0 || v.startFrame < m_voices[oldest].startFrame)
				{
					oldest = i;
				}
				if (v.slot == slot)
				{
					++count;
					if (oldestOfSlot < 0 || v.startFrame < m_voices[oldestOfSlot].startFrame)
					{
						oldestOfSlot = i;
					}
				}
			}
			const int target = count >= maxPoly ? oldestOfSlot : (freeVoice >= 0 ? freeVoice : oldest);
			m_voices[target] = Voice{ pcm, slot, volume, 0, frame };
			m_started.fetch_add(1, std::memory_order_relaxed);
		}

		void mixSegment(float* out, std::uint32_t frames, int channels, float gain)
		{
			for (auto& v : m_voices)
			{
				if (!v.pcm)
				{
					continue;
				}
				const std::uint32_t n = (std::min)(frames, v.pcm->frames - v.pos);
				const float g = v.volume * gain;
				const float* src = v.pcm->data.data() + static_cast<std::size_t>(v.pos) * channels;
				for (std::uint32_t i = 0; i < n * static_cast<std::uint32_t>(channels); ++i)
				{
					out[i] += src[i] * g;
				}
				v.pos += n;
				if (v.pos >= v.pcm->frames)
				{
					v.pcm = nullptr;
				}
			}
		}

	public:
		FastSampleMixer() = default;
		FastSampleMixer(const FastSampleMixer&) = delete;
		FastSampleMixer& operator=(const FastSampleMixer&) = delete;

		// ---- backend (main thread, while render() is not running) ----

		// Sets the format and starts accepting render() calls. Clears voices, pending starts and the clock.
		void start(double rate, int channels)
		{
			m_rate.store(rate);
			m_channels.store(channels);
			for (auto& v : m_voices)
			{
				v = Voice{};
			}
			m_numPending = 0;
			m_frame = 0;
			m_frameNow.store(0);
			m_clockCount = m_clockIndex = 0;
			m_clockValid.store(false);
			m_tail.store(m_head.load());
			m_running.store(true, std::memory_order_release);
		}

		// render() will not be called any more (the DSP was removed or its stream freed): queued events are
		// dropped and retired PCM can be freed at once
		void stop()
		{
			m_running.store(false, std::memory_order_release);
			m_clockValid.store(false);
			std::lock_guard lock(m_producerMutex);
			m_tail.store(m_head.load());
			m_processedSeq.store(m_nextSeq - 1);
			collectLocked();
		}

		bool running() const
		{
			return m_running.load(std::memory_order_acquire);
		}

		void setOutputLatency(double sec)
		{
			m_outputLatencyNs.store(static_cast<std::int64_t>(std::llround(sec * 1e9)), std::memory_order_relaxed);
		}

		double outputLatencySec() const
		{
			return m_outputLatencyNs.load(std::memory_order_relaxed) * 1e-9;
		}

		void setGain(float gain)
		{
			m_gain.store(gain, std::memory_order_relaxed);
		}

		double rate() const
		{
			return m_rate.load(std::memory_order_relaxed);
		}

		int channels() const
		{
			return m_channels.load(std::memory_order_relaxed);
		}

		// median callback period (0 until the first render)
		double periodSec() const
		{
			return m_periodSec.load(std::memory_order_relaxed);
		}

		bool clockValid() const
		{
			return m_clockValid.load(std::memory_order_acquire);
		}

		std::uint64_t lateCount() const
		{
			return m_late.load(std::memory_order_relaxed);
		}

		std::uint64_t droppedCount() const
		{
			return m_dropped.load(std::memory_order_relaxed);
		}

		std::uint64_t startedCount() const
		{
			return m_started.load(std::memory_order_relaxed);
		}

		// first frame of the next render (producers: a snapshot)
		std::uint64_t frameNow() const
		{
			return m_frameNow.load(std::memory_order_acquire);
		}

		// ---- producers ----

		// Takes ownership of pcm (at the mixer's rate and channel count). Returns the slot, or -1 if full.
		int registerSample(std::unique_ptr<FastPcm> pcm, int maxPolyphony)
		{
			std::lock_guard lock(m_producerMutex);
			collectLocked();
			for (int i = 0; i < kMaxSlots; ++i)
			{
				if (!m_used[i])
				{
					m_used[i] = true;
					m_releaseSeq[i] = 0;
					m_slots[i].maxPolyphony.store((std::max)(1, maxPolyphony), std::memory_order_relaxed);
					m_slots[i].pcm.store(pcm.get(), std::memory_order_release);
					m_owned[i] = std::move(pcm);
					return i;
				}
			}
			return -1;
		}

		// The slot's voices stop; its PCM is freed once render() has seen the release (or at stop()).
		void releaseSample(int slot)
		{
			if (slot < 0 || slot >= kMaxSlots)
			{
				return;
			}
			std::lock_guard lock(m_producerMutex);
			if (!m_used[slot] || m_releaseSeq[slot] != 0)
			{
				return;
			}
			Event e{ EventType::kRelease, slot };
			e.seq = m_nextSeq++;
			m_releaseSeq[slot] = e.seq;
			if (!running() || !push(e))
			{
				// nothing will render it: the audio thread holds no pointer once it is not running; if the queue is
				// full while running, wait for render() to catch up
				if (running())
				{
					while (!push(e))
					{
						std::this_thread::yield();
					}
				}
				else
				{
					m_processedSeq.store((std::max)(m_processedSeq.load(), e.seq));
				}
			}
			collectLocked();
		}

		// frees retired PCM (also done by registerSample / releaseSample)
		void collect()
		{
			std::lock_guard lock(m_producerMutex);
			collectLocked();
		}

	private:
		void collectLocked()
		{
			const std::uint64_t done = m_processedSeq.load(std::memory_order_acquire);
			for (int i = 0; i < kMaxSlots; ++i)
			{
				if (m_used[i] && m_releaseSeq[i] != 0 && m_releaseSeq[i] <= done)
				{
					m_slots[i].pcm.store(nullptr, std::memory_order_relaxed);
					m_owned[i].reset();
					m_used[i] = false;
					m_releaseSeq[i] = 0;
				}
			}
		}

	public:
		bool play(int slot, float volume)
		{
			return slot >= 0 && pushLocked(Event{ EventType::kPlayAsap, slot, volume });
		}

		// t = when the sound should be heard
		bool playAt(int slot, float volume, TimePoint t)
		{
			return slot >= 0 && pushLocked(Event{ EventType::kPlayAtTime, slot, volume, ToNs(t) });
		}

		bool playAtFrame(int slot, float volume, std::uint64_t frame)
		{
			return slot >= 0 && pushLocked(Event{ EventType::kPlayAtFrame, slot, volume, static_cast<std::int64_t>(frame) });
		}

		void stopSample(int slot)
		{
			if (slot >= 0)
			{
				pushLocked(Event{ EventType::kStop, slot });
			}
		}

		void cancelPending()
		{
			pushLocked(Event{ EventType::kCancelPending });
		}

		void stopAll()
		{
			pushLocked(Event{ EventType::kStopAll });
		}

		// ---- audio thread ----

		// Adds the voices to out (interleaved, channels() channels). nowNs: steady_clock time of this call's start,
		// in ns since its epoch. Call with the whole device block when possible: the clock assumes each call renders
		// the frames that are due at its start.
		void render(float* out, std::uint32_t frames, std::int64_t nowNs)
		{
			if (!running() || frames == 0)
			{
				return;
			}
			const int channels = m_channels.load(std::memory_order_relaxed);
			updateClock(nowNs, frames);
			const std::int64_t latencyNs = m_outputLatencyNs.load(std::memory_order_relaxed);

			// events
			const std::size_t head = m_head.load(std::memory_order_acquire);
			std::size_t tail = m_tail.load(std::memory_order_relaxed);
			std::uint64_t lastSeq = 0;
			for (; tail != head; ++tail)
			{
				const Event& e = m_queue[tail & (kQueueSize - 1)];
				lastSeq = e.seq;
				switch (e.type)
				{
				case EventType::kPlayAsap:
					addPending(Pending{ e.slot, e.volume, m_frame, 0, false });
					break;
				case EventType::kPlayAtTime:
					addPending(Pending{ e.slot, e.volume, 0, e.when - latencyNs, true });
					break;
				case EventType::kPlayAtFrame:
					addPending(Pending{ e.slot, e.volume, static_cast<std::uint64_t>(e.when), 0, false });
					break;
				case EventType::kStop:
					stopSlotVoices(e.slot);
					dropPending(e.slot);
					break;
				case EventType::kCancelPending:
					dropPending(-1);
					break;
				case EventType::kStopAll:
					stopSlotVoices(-1);
					dropPending(-1);
					break;
				case EventType::kRelease:
					stopSlotVoices(e.slot);
					dropPending(e.slot);
					break;
				}
			}
			m_tail.store(tail, std::memory_order_release);
			if (lastSeq)
			{
				m_processedSeq.store(lastSeq, std::memory_order_release);
			}

			// pending starts due in this block, in frame order (time-based ones resolved with the current clock)
			const std::uint64_t end = m_frame + frames;
			struct Due
			{
				std::uint64_t frame;
				int index;
			};
			Due due[kMaxPending];
			int numDue = 0;
			for (int i = 0; i < m_numPending; ++i)
			{
				Pending& p = m_pending[i];
				if (p.byTime)
				{
					const double f = frameAtNsInternal(p.timeNs);
					p.frame = f <= 0.0 ? 0 : static_cast<std::uint64_t>(std::llround(f));
				}
				if (p.frame < end)
				{
					due[numDue++] = Due{ p.frame, i };
				}
			}
			std::sort(due, due + numDue, [](const Due& a, const Due& b) { return a.frame != b.frame ? a.frame < b.frame : a.index < b.index; });

			const float gain = m_gain.load(std::memory_order_relaxed);
			std::uint64_t pos = m_frame;
			for (int k = 0; k <= numDue; ++k)
			{
				const std::uint64_t at = k < numDue ? (std::max)(due[k].frame, m_frame) : end;
				if (at > pos)
				{
					mixSegment(out + (pos - m_frame) * channels, static_cast<std::uint32_t>(at - pos), channels, gain);
					pos = at;
				}
				if (k < numDue)
				{
					const Pending& p = m_pending[due[k].index];
					if (p.frame < m_frame)
					{
						m_late.fetch_add(1, std::memory_order_relaxed);
					}
					startVoice(p.slot, p.volume, pos);
				}
			}
			// remove the started ones
			if (numDue)
			{
				int n = 0;
				for (int i = 0; i < m_numPending; ++i)
				{
					if (m_pending[i].frame >= end)
					{
						m_pending[n++] = m_pending[i];
					}
				}
				m_numPending = n;
			}
			m_frame = end;
			m_frameNow.store(end, std::memory_order_release);
		}

		// frame clock for producers: the frame rendered at time t (before render() has run: 0)
		double frameAt(TimePoint t) const
		{
			if (!clockValid())
			{
				return 0.0;
			}
			return frameAtNsInternal(ToNs(t));
		}
	};
}
