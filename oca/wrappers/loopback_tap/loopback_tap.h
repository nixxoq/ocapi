// loopback_tap.h
#ifndef LOOPBACK_TAP_H
#define LOOPBACK_TAP_H
#include <windows.h>
#include <mmreg.h>
#include <vector>

// NT5 has no audio engine that could give out the mix of chosen processes. So the wrappers of mmdevapi, dsound and
// wdmaud copy what a process plays into a shared section while somebody records, and the recorder (process_loopback
// in mmdevapi_wrapper) mixes what it needs.

// All streams use one time line: performance counter time in frames of this rate.
const UINT32 TAP_RATE = 48000;
const UINT32 TAP_CHANNELS = 2;
const UINT32 TAP_RING_FRAMES = 1 << 17; // 2.7 s, must be a power of two
const UINT32 TAP_SLOTS = 16;
const DWORD TAP_VIEW = 0x10000; // views start at multiples of 64 KB
extern const wchar_t TAP_NAME[];

struct TapHeader {
    volatile LONG readerTick; // GetTickCount of the last read, writers rest when it is old
};
struct TapSlot {
    volatile LONG pid; // 0 = free
    LONG reserved;
    volatile LONGLONG start; // valid frames are [start, end), at most one ring
    volatile LONGLONG end;
    float data[TAP_RING_FRAMES * TAP_CHANNELS];
};
const DWORD TAP_SLOT_VIEW = (sizeof(TapSlot) + TAP_VIEW - 1) & ~(TAP_VIEW - 1);

// QueryInterface for this on an IDirectSound of dsound_wrapper turns recording off for its buffers. It returns no object.
const GUID IID_OcaDirectSoundNoTap = { 0x5d0a7c1e, 0x3b52, 0x4e0f, { 0x9a, 0x61, 0x0c, 0x2f, 0x7e, 0x84, 0xd1, 0x36 } };

LONGLONG TapNow();
LONGLONG Load64(volatile LONGLONG* p);
void Store64(volatile LONGLONG* p, LONGLONG value);
void ConvertToFloat(const BYTE* src, const WAVEFORMATEXTENSIBLE& srcFmt, float* destFloat, UINT32 frames);
// Fills an extensible format from any PCM or float format, false if it is another one.
bool TapFormat(const WAVEFORMATEX* source, WAVEFORMATEXTENSIBLE* format);

// A slot of the section, held while somebody records.
class TapWriter {
public:
    TapWriter();
    ~TapWriter();
    bool Attach(); // true if somebody records
    void Detach();
    void Put(LONGLONG position, const float* samples, UINT32 frames); // NULL = silence
    TapSlot* slot;
private:
    HANDLE section;
    TapHeader* header;
    DWORD lastTry;
    TapWriter(const TapWriter&);
    TapWriter& operator=(const TapWriter&);
};

// Converts a stream to the format of the time line and follows the clock of the sound card.
class TapResampler {
public:
    TapResampler() { Reset(); }
    void Reset();
    // drift: how many frames of the time line the stream is behind its true place. jump: the stream was interrupted.
    void Convert(const BYTE* data, const WAVEFORMATEXTENSIBLE& format, UINT32 frames, float left, float right, LONGLONG drift, bool jump, std::vector<float>& output);
private:
    double position;
    double averageDrift; // seconds
    double clockError; // learned speed difference
    float lastFrame[TAP_CHANNELS];
};
const LONGLONG TAP_MAX_DRIFT = TAP_RATE / 10;

// One stream in its own slot. The owner serializes the calls.
class LoopbackTap {
public:
    // paddingFrames: frames of the stream that will be played before these.
    void Write(const BYTE* data, const WAVEFORMATEXTENSIBLE& format, UINT32 frames, UINT32 paddingFrames, float gain);
    // Playback stopped: what was not played yet will not be heard.
    void Stop();
private:
    TapWriter writer;
    TapResampler resampler;
};

// Many streams of a process in one slot. A thread asks them for new data while somebody records.
struct TapBlock {
    std::vector<BYTE> data;
    WAVEFORMATEXTENSIBLE format; // with the current playback rate
    UINT32 frames;
    LONGLONG padding; // frames until the first one is played, negative if it is late
    float left, right;
};
class TapSource {
public:
    TapSource() : end(0), skipping(false) {}
    // false if there is nothing new
    virtual bool Read(TapBlock& block) = 0;
protected:
    virtual ~TapSource() {}
private:
    friend class LoopbackMixer;
    TapResampler resampler;
    LONGLONG end;
    bool skipping;
};
class LoopbackMixer {
public:
    static LoopbackMixer* Get();
    void Add(TapSource* source);
    void Remove(TapSource* source); // the source is not used any more after the return
private:
    LoopbackMixer();
    void Tick();
    void Flush(LONGLONG to);
    static DWORD WINAPI Thread(LPVOID param);
    CRITICAL_SECTION cs;
    std::vector<TapSource*> sources;
    bool running;
    volatile bool active;
    TapWriter writer;
    std::vector<float> ring; // sums that were not flushed yet
    LONGLONG flushed;
};
#endif
