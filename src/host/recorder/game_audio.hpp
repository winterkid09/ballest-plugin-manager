#pragma once

#include "capture_format_utils.hpp"

#include <audioclient.h>
#include <wrl/client.h>

#include <cstdint>
#include <vector>

namespace recording {

// One packet of the game's audio: 48 kHz stereo 16-bit PCM, stamped with the capture clock's `at`.
struct AudioChunk { int64_t at; Bytes data; };

// Captures only this process's audio (process loopback, Windows build 20348+), never the user's whole audio endpoint.
// The constructor throws Failure when the capture can't start.
class GameAudio {
    Microsoft::WRL::ComPtr<IAudioClient> client_;
    Microsoft::WRL::ComPtr<IAudioCaptureClient> capture_;
public:
    ~GameAudio();
    GameAudio();
    std::vector<AudioChunk> Poll();
};

}
