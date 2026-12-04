#include "ksmaudio/ksmaudio.hpp"

#ifdef KSMAUDIO_BACKEND_WEB

#include "WebAudioEngine.hpp"

namespace ksmaudio
{
	bool Init([[maybe_unused]] void* hWnd, [[maybe_unused]] AudioBackend audioBackend, [[maybe_unused]] const std::string& asioDriver, [[maybe_unused]] bool allowFallback)
	{
		return web::Engine().init();
	}

	AudioLatencySnapshot GetAudioLatencySnapshot()
	{
		return {};
	}
	AudioOutputChangeResult ApplyOutputChange(void*, const AudioOutputRequest&)
	{
		return {};
	}
	void SetOutputTransitionGain(double)
	{
	}
	void CancelScheduledSounds()
	{
	}
	OutputBatchLock::OutputBatchLock()
		: m_locked(false)
	{
	}
	OutputBatchLock::~OutputBatchLock()
	{
	}
	std::vector<std::string> GetASIODrivers()
	{
		return {};
	}
	const AudioOutputStatus& GetAudioOutputStatus()
	{
		static const AudioOutputStatus status{};
		return status;
	}
	bool IsASIOActive()
	{
		return false;
	}
	std::string GetAudioOutputFailure()
	{
		return {};
	}

	void Terminate()
	{
		web::Engine().terminate();
	}

	int GetLastErrorCode()
	{
		// Webバックエンドではエラーコードは未対応
		return 0;
	}

	void SetMute(bool isMute)
	{
		web::Engine().setMuted(isMute);
	}

	void SetMasterVolume(double volume)
	{
		web::Engine().setMasterVolume(volume);
	}
}

#endif
