#pragma once
// Fast samples (KSM_LAZER_FAST_SE, LazerTiming.hpp): internal access to the device-mix voice mixer.
#include "ksmaudio/FastSampleMixer.hpp"

namespace ksmaudio::detail
{
	// Process lifetime. running() only while its DSP is attached to the device mix.
	FastSampleMixer& FastMixer();
}
