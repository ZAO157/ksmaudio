#pragma once
#include "Stream.hpp"
#include <functional>
#include "StreamWithEffects.hpp"
#include "Sample.hpp"
#include "AudioEffect/All.hpp"

namespace ksmaudio
{
	constexpr DWORD kSampleRate = 44100;
	constexpr DWORD kBufferSizeMs = 200;
	constexpr DWORD kUpdatePeriodMs = 100;
	constexpr DWORD kUpdateThreads = 2;

	/// @brief 音声出力バックエンド
	enum class AudioBackend
	{
		/// @brief BASSのデフォルト出力を使用
		Default,

		/// @brief DirectSound出力を使用(Windowsのみ)
		DirectSound,

		ASIO,
	};

	/// @brief 音声処理を初期化
	/// @param hWnd Windowsの場合はメインウィンドウのHWND、それ以外ではnullptr
	/// @param audioBackend Windowsで使用する音声出力バックエンド。それ以外の環境では無視される
	/// @return 成功時true、失敗時false(失敗時はGetLastErrorCode()でBASSエラーコードを取得可能)
	[[nodiscard]]
	bool Init(void* hWnd, AudioBackend audioBackend = AudioBackend::Default, const std::string& asioDriver = "", bool allowFallback = true);

	// Synchronous startup diagnostics; observer is never called by the audio callback.
	[[nodiscard]] bool InitWithTrace(void* hWnd, AudioBackend backend, const std::string& driver,
									 const std::function<void(const char*)>& observer, bool allowFallback = true);

	struct AudioOutputStatus
	{
		AudioBackend backend = AudioBackend::Default;
		std::string driver;
		double sampleRate = 0.0;
		unsigned int bufferSamples = 0;
		double latencySec = 0.0;
		std::string warning;
	};

	// ASIO clock (Claude's fix, 2026-11-27): the mixer position used for the audible clock is the end
	// of the block rendered by the last callback, which is heard one block later than its start. With
	// this on (default), the audible position is taken (output latency + one block) back from it;
	// 0 restores the previous behaviour (clock one block ahead of the sound).
#ifndef KSM_ASIO_AUDIBLE_BLOCK_FIX
#define KSM_ASIO_AUDIBLE_BLOCK_FIX 1
#endif

	struct AudioLatencySnapshot
	{
		AudioOutputStatus output;
		bool available = false;
		bool reportedValid = false;
		bool predictionValid = false;
		double blockSec = 0, predictedMinSec = 0, predictedMeanSec = 0, predictedMaxSec = 0;
		// ASIO: from the end of the last rendered block (mixer position) to the moment it is heard
		double renderToAudibleSec = 0;
		std::uint64_t outputFrame = 0, generation = 0, scheduledEvents = 0, lateEvents = 0, rejectedEvents = 0;
	};
	struct AudioOutputRequest
	{
		AudioBackend backend = AudioBackend::Default;
		std::string driver;
		// Synchronous main-thread diagnostics only; never called by the audio callback.
		std::function<void(const char*)> progress;
	};
	struct AudioOutputChangeResult
	{
		bool success = false, restoredPrevious = false, available = false;
		std::string error;
	};
	AudioLatencySnapshot GetAudioLatencySnapshot();
	AudioOutputChangeResult ApplyOutputChange(void* window, const AudioOutputRequest& request);
	void SetOutputTransitionGain(double gain);
	void CancelScheduledSounds();
	// Main-thread batch operations share the callback boundary (ASIO only).
	class OutputBatchLock
	{
		bool m_locked;

	public:
		OutputBatchLock();
		~OutputBatchLock();
		OutputBatchLock(const OutputBatchLock&) = delete;
		OutputBatchLock& operator=(const OutputBatchLock&) = delete;
	};
	std::vector<std::string> GetASIODrivers();
	const AudioOutputStatus& GetAudioOutputStatus();
	bool IsASIOActive();

	/// @brief How early sound effects are started before their audible time (non-ASIO output), in seconds.
	/// Official: fixed 70 ms on Windows, 35 ms elsewhere. KSM_LAZER_TIMING: KSM_LAZER_SE_LEAD_MS (same default).
	double SELatencySec();

	// Fast samples (KSM_LAZER_FAST_SE, non-ASIO output; Claude): sound effects mixed inside the device mix,
	// started on an exact output frame. True while the mixer is attached (KSM_LAZER_FAST_SE and a non-ASIO device mix).
	bool FastSamplesActive();
	/// @brief How far ahead chart-timed sounds should be handed to Sample::playAt (render-to-audible latency plus two
	/// device periods), in seconds. Also refreshes the mixer's latency setting; call once per game frame.
	double FastSamplesLookaheadSec();
	// Nonempty when the driver requests a reset/rate change or stops producing audio.
	std::string GetAudioOutputFailure();

	void Terminate();

	/// @brief 直前のBASS関数のエラーコード(BASS_ErrorGetCode)を取得
	[[nodiscard]]
	int GetLastErrorCode();

	void SetMute(bool isMute);

	/// @brief マスターボリュームを設定
	/// @param volume 音量(0.0〜1.0)
	void SetMasterVolume(double volume);
}
