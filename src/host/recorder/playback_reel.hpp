// The playback window's video and sound (playback_window.hpp): a run's files, end to end, read and decoded ahead on threads of
// their own. MP4s and the recordings Windows can read are decoded by the graphics card where it can, straight into textures that are
// drawn as they are; PyroWave and raw recordings go through the processor's memory.
#pragma once

#include "native_capture.hpp"

#include <windows.h>
#include <d3d11.h>
#include <mfobjects.h>
#include <objidl.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace playback {

// One file of a run: `open` gives a stream of its own from the start each time. The file can be deleted or renamed meanwhile.
struct Piece {
    std::wstring name;                                  // what it is called, for its container's sake
    std::shared_ptr<void> file;                         // open for as long as the piece is there, or
    Microsoft::WRL::ComPtr<IStream> memory;             // the recording in memory
    bool pyrowave = false, raw = false, h264 = false;
};
// A piece of the file at `path`; throws recording::Failure when it can't be opened.
Piece OpenFile(const std::wstring& path);
Microsoft::WRL::ComPtr<IStream> OpenStream(const Piece& piece);

struct Picture {
    int64_t at = 0;                                     // from the first file's start, in 100 ns units
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;    // NV12 or P010
    unsigned slice = 0;
    unsigned width = 0, height = 0;                     // of the picture in it (its top left): decoders pad it
    bool fullRange = false;
    Microsoft::WRL::ComPtr<IUnknown> held;              // keeps the decoder from using the texture again
};

// Signalled whenever there may be something new to show.
struct Bell {
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Bell() = default;
    Bell(const Bell&) = delete;
    Bell& operator=(const Bell&) = delete;
    ~Bell() { if (event) CloseHandle(event); }
    void Ring() const { if (event) SetEvent(event); }
};

class Video {
public:
    // Opens the files in the background; Seek may be called at once.
    Video(std::vector<Piece> pieces, Microsoft::WRL::ComPtr<ID3D11Device> device, Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> manager,
          std::shared_ptr<Bell> bell);
    ~Video();                                           // doesn't wait: the thread ends by itself
    Video(const Video&) = delete;
    Video& operator=(const Video&) = delete;

    struct Facts {
        bool open = false;
        std::string error;                              // it can't be played (any more)
        unsigned width = 0, height = 0;
        double fps = 0;
        int64_t length = 0;
    };
    Facts Now() const;
    // Goes to the frame shown at `at`. What Take gave before stays valid. `rough`: only the one picture near it that is quickest to
    // have, and nothing after it.
    void Seek(int64_t at, bool rough = false);
    // The newest picture due at `at`, if there is one since the last call. `passed`: how many were due, with those left out.
    bool Take(int64_t at, Picture& out, int64_t* passed = nullptr);
    // When the next one is due; -1 when it isn't decoded yet or there is none.
    int64_t NextAt() const;
    bool Ready() const;                                 // the picture of the last Seek is there
    // Decoding may leave out frames before this place, where it can: the clock is there already.
    void Hurry(int64_t at);

    struct State;
private:
    std::shared_ptr<State> state_;
};

// The sound of the same files, played by Windows' default output device. It follows the clock it is told, and is silent until then.
class Sound {
public:
    explicit Sound(std::vector<Piece> pieces);
    ~Sound();
    Sound(const Sound&) = delete;
    Sound& operator=(const Sound&) = delete;
    // The sound of `at` is heard at `now` (QueryPerformanceCounter in 100 ns units, Clock()), and goes on from there.
    // `unrecorded`: only if Windows keeps it out of what is recorded of this program's sound, which it is always asked to.
    void Play(int64_t at, int64_t now, bool unrecorded);
    void Stop();

    struct State;
private:
    std::shared_ptr<State> state_;
};

int64_t Clock();

}
