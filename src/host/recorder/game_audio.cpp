#include "game_audio.hpp"
#include "capture_check.hpp"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <utility>

namespace recording {
namespace {
using Microsoft::WRL::ComPtr;

class AudioActivation final : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
    std::atomic<ULONG> references_{1};
public:
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HRESULT result = E_PENDING;
    ComPtr<IAudioClient> client;
    ~AudioActivation() { if (done) CloseHandle(done); }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --references_;
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IActivateAudioInterfaceCompletionHandler))
            *out = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
        else if (iid == __uuidof(IAgileObject)) *out = static_cast<IAgileObject*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override {
        ComPtr<IUnknown> activated;
        HRESULT activation = E_FAIL;
        result = operation->GetActivateResult(&activation, &activated);
        if (SUCCEEDED(result)) result = activation;
        if (SUCCEEDED(result)) result = activated.As(&client);
        SetEvent(done);
        return S_OK;
    }
};
}

GameAudio::~GameAudio() { if (client_) client_->Stop(); }

GameAudio::GameAudio() {
    // Process loopback (Windows build 20348+), never the user's whole audio endpoint.
    struct Activation { DWORD type, process, mode; } activation{1, GetCurrentProcessId(), 0};
    PROPVARIANT parameters{};
    parameters.vt = VT_BLOB;
    parameters.blob.cbSize = sizeof activation;
    parameters.blob.pBlobData = reinterpret_cast<BYTE*>(&activation);
    ComPtr<AudioActivation> completion;
    completion.Attach(new AudioActivation());
    Require(completion->done != nullptr, "create game-audio activation event");
    ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
    Check(ActivateAudioInterfaceAsync(L"VAD\\Process_Loopback", __uuidof(IAudioClient), &parameters,
                                     completion.Get(), &operation), "activate game-only audio (Windows build 20348+ required)");
    Require(WaitForSingleObject(completion->done, 10000) == WAIT_OBJECT_0, "game-only audio activation timed out");
    Check(completion->result, "activate game-only audio (Windows build 20348+ required)");
    client_ = completion->client;
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_PCM;
    format.nChannels = 2;
    format.nSamplesPerSec = 48000;
    format.wBitsPerSample = 16;
    format.nBlockAlign = 4;
    format.nAvgBytesPerSec = 192000;
    Check(client_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK |
                             AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                             200000, 0, &format, nullptr), "initialize game-only PCM audio");
    Check(client_->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(capture_.GetAddressOf())),
          "get game audio capture stream");
    Check(client_->Start(), "start game audio capture");
}

std::vector<AudioChunk> GameAudio::Poll() {
    std::vector<AudioChunk> chunks;
    UINT32 available = 0;
    Check(capture_->GetNextPacketSize(&available), "read game audio packet size");
    while (available) {
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        UINT64 position = 0, time = 0;
        Check(capture_->GetBuffer(&data, &frames, &flags, &position, &time), "read game audio");
        AudioChunk chunk{static_cast<int64_t>(time), Bytes(static_cast<size_t>(frames) * 4, 0)};
        if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT)) std::memcpy(chunk.data.data(), data, chunk.data.size());
        Check(capture_->ReleaseBuffer(frames), "release game audio packet");
        Require(!(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR), "game audio timestamps are unavailable");
        chunks.push_back(std::move(chunk));
        Check(capture_->GetNextPacketSize(&available), "read next game audio packet size");
    }
    return chunks;
}

}
