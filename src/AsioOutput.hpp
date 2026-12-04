#pragma once
#include "ksmaudio/Backend.hpp"
#include "ksmaudio/Sample.hpp"
#include "ksmaudio/FastSampleMixer.hpp"

namespace ksmaudio::detail
{
	void ForgetChannel(DWORD channel);
	void LockOutput();
	void UnlockOutput();
	bool ScheduleSample(const Sample* sample, std::uint64_t frame, double volume);
	void CancelSample(const Sample* sample);
	std::uint64_t OutputFrame();
	std::uint64_t OutputGeneration();
	bool AttachOutputChannel(DWORD channel);
	bool PlayOutputChannel(DWORD channel, bool restart = false);
	bool PauseOutputChannel(DWORD channel);
	bool StopOutputChannel(DWORD channel);
	DWORD OutputChannelIsActive(DWORD channel);
	QWORD OutputChannelGetPosition(DWORD channel);
	QWORD OutputChannelGetRenderPosition(DWORD channel);
	bool OutputChannelSetPosition(DWORD channel, QWORD pos);
	DWORD OutputChannelGetData(DWORD channel, void* buffer, DWORD length);
	double SecondsSinceOutputCallback();
	double LimiterDelaySec();
	std::uint64_t RenderToAudibleFrames();
	// fast samples (KSM_LAZER_FAST_SE): the device-mix voice mixer; running() only while it is attached
	FastSampleMixer& FastMixer();
}
