#pragma once
// Scoped flush-to-zero / denormals-are-zero for a DSP callback (Claude). Without it the float biquads decay into
// subnormal limit cycles after digital silence (about 110 ns per sample instead of 4 on x86); with it they reach
// exact 0 within 0.01-2 s. Whether BASS sets FTZ on its threads is not documented, so every DSP callback sets it
// for its own duration and restores the caller's mode. Normal-range arithmetic is unchanged.
#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__SSE__)
#include <xmmintrin.h>
#define KSMAUDIO_HAS_MXCSR 1
#endif

namespace ksmaudio::detail
{
	class DenormalGuard
	{
#ifdef KSMAUDIO_HAS_MXCSR
		unsigned int m_saved;

	public:
		DenormalGuard()
			: m_saved(_mm_getcsr())
		{
			_mm_setcsr(m_saved | 0x8040u); // FTZ (bit 15) | DAZ (bit 6)
		}
		~DenormalGuard()
		{
			_mm_setcsr(m_saved);
		}
#else
	public:
		DenormalGuard() = default;
#endif
		DenormalGuard(const DenormalGuard&) = delete;
		DenormalGuard& operator=(const DenormalGuard&) = delete;
	};
}
