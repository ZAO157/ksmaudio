#pragma once
#include <unordered_map>
#include "ksmaudio/AudioEffect/AudioEffectParam.hpp"

#include <cmath>

// KSM_DLAY_REVERB (default false): delay = 3000 samples and depth = 0 samples turn the flanger into a
// reverb (see FlangerDSP.cpp). false: the flanger is exactly the official one.
// The flag is read only in FlangerDSP.cpp: every header (struct layouts, inline code) is the same either way,
// because the game project instantiates the effect classes (BGM.cpp) and the flag may be set for ksmaudio only.
#ifndef KSM_DLAY_REVERB
#define KSM_DLAY_REVERB false
#endif

namespace ksmaudio::AudioEffect
{
	struct FlangerDSPParams
	{
		float period = 4.0f; // 4s = 2 bars at 120 BPM
		float delay = 30.0f;
		float depth = 45.0f;
		float feedback = 0.6f;
		float stereoWidth = 0.0f;
		float vol = 0.75f;
		float mix = 0.8f;
		float reverbPreDelaySec = 0.03125f; // hidden reverb only: from period (see render); unused by the flanger
		float periodRaw = 2.0f;             // the chart's period value as written (DLAY IR mode matches it exactly)
	};

	struct FlangerParams
	{
		Param period = DefineParam(Type::kLength, "2.0");
		Param delay = DefineParam(Type::kSample, "30samples");
		Param depth = DefineParam(Type::kSample, "45samples");
		Param feedback = DefineParam(Type::kRate, "60%");
		Param stereoWidth = DefineParam(Type::kRate, "0%");
		Param vol = DefineParam(Type::kRate, "75%");
		Param mix = DefineParam(Type::kRate, "0%>80%");

		const std::unordered_map<ParamID, Param*> dict = {
			{ ParamID::kPeriod, &period },
			{ ParamID::kDelay, &delay },
			{ ParamID::kDepth, &depth },
			{ ParamID::kFeedback, &feedback },
			{ ParamID::kStereoWidth, &stereoWidth },
			{ ParamID::kVol, &vol },
			{ ParamID::kMix, &mix },
		};

		FlangerDSPParams render(const Status& status, bool isOn)
		{
			// Hidden reverb pre-delay from period: a tempo-synced period (measures: "2", "1/2") gives
			// period / 128, so the default 2 is a 1/64 note (31 ms at 120 BPM, 21 ms at 180); an absolute
			// period ("20ms", "0.05s") is the pre-delay itself. The flanger itself ignores it.
			const float periodRaw = isOn ? std::lerp(period.valueSet.onMin, period.valueSet.onMax, status.v) : period.valueSet.off;
			const float periodSec = GetValue(period, status, isOn);
			return {
				.period = periodSec,
				.delay = GetValue(delay, status, isOn),
				.depth = GetValue(depth, status, isOn),
				.feedback = GetValue(feedback, status, isOn),
				.stereoWidth = GetValue(stereoWidth, status, isOn),
				.vol = GetValue(vol, status, isOn),
				.mix = GetValue(mix, status, isOn),
				.reverbPreDelaySec = periodRaw > 0.0f ? periodSec / 128.0f : periodSec,
				.periodRaw = periodRaw,
			};
		}

		FlangerDSPParams renderByFX(const Status& status, std::optional<std::size_t> laneIdx)
		{
			const bool isOn = laneIdx.has_value();
			return render(status, isOn);
		}

		FlangerDSPParams renderByLaser(const Status& status, bool isOn)
		{
			return render(status, isOn);
		}
	};
}
