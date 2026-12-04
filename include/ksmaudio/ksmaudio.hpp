#pragma once
#include "Stream.hpp"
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
	};

	/// @brief 音声処理を初期化
	/// @param hWnd Windowsの場合はメインウィンドウのHWND、それ以外ではnullptr
	/// @param audioBackend Windowsで使用する音声出力バックエンド。それ以外の環境では無視される
	/// @return 成功時true、失敗時false(失敗時はGetLastErrorCode()でBASSエラーコードを取得可能)
	[[nodiscard]]
	bool Init(void* hWnd, AudioBackend audioBackend = AudioBackend::Default);

	void Terminate();

	/// @brief 直前のBASS関数のエラーコード(BASS_ErrorGetCode)を取得
	[[nodiscard]]
	int GetLastErrorCode();

	void SetMute(bool isMute);

	/// @brief マスターボリュームを設定
	/// @param volume 音量(0.0〜1.0)
	void SetMasterVolume(double volume);

	/// @brief Re-attach the master limiter if BASS freed the device mix stream (output format change).
	/// Cheap when already attached; called when a Stream is created.
	void EnsureMasterLimiter();

	/// @brief Extra output delay added by the master limiter in seconds (0 when it is not attached)
	[[nodiscard]]
	double MasterLimiterDelaySec();

	/// @brief Smallest master limiter gain since the previous call (1 = no limiting); for metering/logging
	[[nodiscard]]
	float TakeMasterLimiterMinGain();

	/// @brief How early sound effects are started before their audible time, in seconds.
	/// Official: fixed 70 ms on Windows, 35 ms elsewhere. KSM_LAZER_TIMING: KSM_LAZER_SE_LEAD_MS (same default).
	double SELatencySec();

	/// @brief Fast samples (KSM_LAZER_FAST_SE; Claude): sound effects mixed inside BASS's device mix and started on an
	/// exact output frame. True while the mixer is attached (flag on and a floating-point device mix available).
	[[nodiscard]]
	bool FastSamplesActive();

	/// @brief How far ahead chart-timed sounds should be handed to Sample::playAt (render-to-audible latency plus two
	/// device periods), in seconds. Also refreshes the mixer's latency setting; call once per game frame.
	double FastSamplesLookaheadSec();

	/// @brief Drops the fast samples' pending (not yet started) sounds; call on pause and seek. No-op without them.
	void CancelScheduledSounds();
}
