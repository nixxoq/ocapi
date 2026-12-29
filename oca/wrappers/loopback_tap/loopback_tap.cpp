// loopback_tap.cpp
#include <algorithm>
#include <cstdint>
#include <cstring>
#include "loopback_tap.h"
#include <initguid.h>
#include <ks.h>
#include <ksmedia.h>
using std::vector;

const wchar_t TAP_NAME[] = L"Local\\OcaProcessLoopback1";
static const DWORD READER_TIMEOUT = 2000;
static const DWORD RETRY_INTERVAL = 250;

static bool IsFloatFormat(const WAVEFORMATEXTENSIBLE& fmt) {
    return (IsEqualGUID(fmt.SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) && fmt.Format.wBitsPerSample == 32);
}
void ConvertToFloat(const BYTE* src, const WAVEFORMATEXTENSIBLE& srcFmt, float* destFloat, UINT32 frames) {
    UINT32 channels = srcFmt.Format.nChannels;
    UINT32 samples = frames * channels;
    UINT32 bits = srcFmt.Format.wBitsPerSample;
    if (IsFloatFormat(srcFmt)) {
        memcpy(destFloat, src, frames * srcFmt.Format.nBlockAlign);
    }
    else if (bits == 8) {
        for (UINT32 i = 0; i < samples; ++i) {
            destFloat[i] = (static_cast<float>(src[i]) - 128.0f) / 128.0f;
        }
    }
    else if (bits == 16) {
        const int16_t* s = reinterpret_cast<const int16_t*>(src);
        for (UINT32 i = 0; i < samples; ++i) {
            destFloat[i] = static_cast<float>(s[i]) / 32768.0f;
        }
    }
    else if (bits == 24) {
        for (UINT32 i = 0; i < samples; ++i) {
            int32_t val = static_cast<int32_t>(src[i * 3]) | (static_cast<int32_t>(src[i * 3 + 1]) << 8) | (static_cast<int32_t>(static_cast<int8_t>(src[i * 3 + 2])) << 16);
            destFloat[i] = static_cast<float>(val) / 8388608.0f;
        }
    }
    else if (bits == 32) {
        const int32_t* s = reinterpret_cast<const int32_t*>(src);
        for (UINT32 i = 0; i < samples; ++i) {
            destFloat[i] = static_cast<float>(s[i]) / 2147483648.0f;
        }
    }
}
bool TapFormat(const WAVEFORMATEX* source, WAVEFORMATEXTENSIBLE* format) {
    ZeroMemory(format, sizeof(*format));
    // The old PCMWAVEFORMAT has no cbSize.
    memcpy(&format->Format, source, sizeof(PCMWAVEFORMAT));
    if (source->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        if (source->cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) return false;
        *format = *reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(source);
    }
    else if (source->wFormatTag == WAVE_FORMAT_PCM) format->SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    else if (source->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) format->SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    else return false;
    const WAVEFORMATEX& f = format->Format;
    if (f.nChannels == 0 || f.nChannels > 8 || f.nSamplesPerSec == 0 || f.nBlockAlign != f.nChannels * f.wBitsPerSample / 8) return false;
    if (IsEqualGUID(format->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)) return f.wBitsPerSample == 32;
    return IsEqualGUID(format->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) && (f.wBitsPerSample == 8 || f.wBitsPerSample == 16 || f.wBitsPerSample == 24 || f.wBitsPerSample == 32);
}
LONGLONG TapNow() {
    static LONGLONG frequency = 0;
    LARGE_INTEGER value;
    if (frequency == 0) {
        QueryPerformanceFrequency(&value);
        frequency = value.QuadPart;
    }
    QueryPerformanceCounter(&value);
    return value.QuadPart / frequency * TAP_RATE + value.QuadPart % frequency * TAP_RATE / frequency;
}
// Plain 64 bit access is not atomic on x86.
LONGLONG Load64(volatile LONGLONG* p) {
    return InterlockedCompareExchange64(p, 0, 0);
}
void Store64(volatile LONGLONG* p, LONGLONG value) {
    LONGLONG old = *p, seen;
    while ((seen = InterlockedCompareExchange64(p, value, old)) != old) old = seen;
}
static bool ReaderActive(const TapHeader* header) {
    return GetTickCount() - static_cast<DWORD>(header->readerTick) < READER_TIMEOUT;
}

TapWriter::TapWriter() : slot(NULL), section(NULL), header(NULL), lastTry(GetTickCount() - RETRY_INTERVAL) {}
TapWriter::~TapWriter() {
    Detach();
}
bool TapWriter::Attach() {
    if (slot) {
        if (ReaderActive(header)) return true;
        Detach();
    }
    DWORD tick = GetTickCount();
    if (tick - lastTry < RETRY_INTERVAL) return false;
    lastTry = tick;
    section = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, TAP_NAME);
    if (!section) return false;
    header = static_cast<TapHeader*>(MapViewOfFile(section, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(TapHeader)));
    if (header && ReaderActive(header)) {
        for (DWORD i = 0; i < TAP_SLOTS; ++i) {
            TapSlot* s = static_cast<TapSlot*>(MapViewOfFile(section, FILE_MAP_READ | FILE_MAP_WRITE, 0, TAP_VIEW + i * TAP_SLOT_VIEW, sizeof(TapSlot)));
            if (!s) break;
            if (InterlockedCompareExchange(&s->pid, static_cast<LONG>(GetCurrentProcessId()), 0) == 0) {
                slot = s;
                return true;
            }
            UnmapViewOfFile(s);
        }
    }
    Detach();
    return false;
}
void TapWriter::Detach() {
    if (slot) {
        Store64(&slot->end, 0);
        Store64(&slot->start, 0);
        InterlockedExchange(&slot->pid, 0);
        UnmapViewOfFile(slot);
        slot = NULL;
    }
    if (header) UnmapViewOfFile(header);
    header = NULL;
    if (section) CloseHandle(section);
    section = NULL;
}
void TapWriter::Put(LONGLONG position, const float* samples, UINT32 frames) {
    while (frames) {
        UINT32 offset = static_cast<UINT32>(position) & (TAP_RING_FRAMES - 1);
        UINT32 count = std::min(frames, TAP_RING_FRAMES - offset);
        if (samples) {
            memcpy(slot->data + offset * TAP_CHANNELS, samples, count * TAP_CHANNELS * sizeof(float));
            samples += count * TAP_CHANNELS;
        }
        else {
            ZeroMemory(slot->data + offset * TAP_CHANNELS, count * TAP_CHANNELS * sizeof(float));
        }
        position += count;
        frames -= count;
    }
}

void TapResampler::Reset() {
    position = averageDrift = clockError = 0.0;
    ZeroMemory(lastFrame, sizeof(lastFrame));
}
void TapResampler::Convert(const BYTE* data, const WAVEFORMATEXTENSIBLE& format, UINT32 frames, float left, float right, LONGLONG drift, bool jump, vector<float>& output) {
    UINT32 channels = format.Format.nChannels;
    UINT32 rate = format.Format.nSamplesPerSec;
    // input[0] is the last frame of the previous call, so interpolation goes on without a seam.
    vector<float> input((frames + 1) * TAP_CHANNELS);
    input[0] = lastFrame[0];
    input[1] = lastFrame[1];
    if (data) {
        vector<float> raw(frames * channels);
        ConvertToFloat(data, format, &raw[0], frames);
        for (UINT32 i = 0; i < frames; ++i) {
            const float* f = &raw[i * channels];
            float l = f[0], r = channels > 1 ? f[1] : f[0];
            if (channels >= 6) {
                // FL FR FC LFE, then pairs of side or back channels
                l += f[2] * 0.7071f;
                r += f[2] * 0.7071f;
                for (UINT32 c = 4; c + 1 < channels; c += 2) {
                    l += f[c] * 0.7071f;
                    r += f[c + 1] * 0.7071f;
                }
            }
            input[(i + 1) * TAP_CHANNELS] = l * left;
            input[(i + 1) * TAP_CHANNELS + 1] = r * right;
        }
    }
    // The sound card has its own clock. Learn its speed and follow it smoothly, because the measured padding is
    // noisy and a quick correction can be heard.
    double seconds = static_cast<double>(frames) / rate;
    averageDrift = jump ? 0.0 : averageDrift + (static_cast<double>(drift) / TAP_RATE - averageDrift) * std::min(1.0, seconds * 5.0);
    clockError = std::max(-0.03, std::min(0.03, clockError + averageDrift * seconds * 0.0156));
    double step = static_cast<double>(rate) / TAP_RATE * (1.0 - clockError - averageDrift * 0.25);
    output.clear();
    output.reserve((static_cast<UINT32>(frames / step) + 2) * TAP_CHANNELS);
    while (position < frames) {
        UINT32 i = static_cast<UINT32>(position);
        float frac = static_cast<float>(position - i);
        for (UINT32 c = 0; c < TAP_CHANNELS; ++c) {
            output.push_back(input[i * TAP_CHANNELS + c] * (1.0f - frac) + input[(i + 1) * TAP_CHANNELS + c] * frac);
        }
        position += step;
    }
    position -= frames;
    lastFrame[0] = input[frames * TAP_CHANNELS];
    lastFrame[1] = input[frames * TAP_CHANNELS + 1];
}

void LoopbackTap::Write(const BYTE* data, const WAVEFORMATEXTENSIBLE& format, UINT32 frames, UINT32 paddingFrames, float gain) {
    if (frames == 0) return;
    bool fresh = writer.slot == NULL;
    if (!writer.Attach()) return;
    if (fresh) resampler.Reset();
    LONGLONG target = TapNow() + static_cast<LONGLONG>(paddingFrames) * TAP_RATE / format.Format.nSamplesPerSec;
    LONGLONG start = Load64(&writer.slot->start), end = Load64(&writer.slot->end), position = end;
    LONGLONG drift = target - end;
    bool jump = start == end || drift > TAP_MAX_DRIFT || drift < -TAP_MAX_DRIFT;
    vector<float> output;
    resampler.Convert(data, format, frames, gain, gain, drift, jump, output);
    UINT32 count = static_cast<UINT32>(output.size() / TAP_CHANNELS);
    if (count == 0 || count > TAP_RING_FRAMES / 2) return;
    if (jump) {
        position = target;
        if (drift < 0) {
            // Played again from the start, or the data was dropped: take back what is not heard any more.
            Store64(&writer.slot->end, position);
            if (start > position) {
                Store64(&writer.slot->start, position);
                start = position;
            }
        }
        else if (start == end || drift > static_cast<LONGLONG>(TAP_RING_FRAMES / 2)) {
            Store64(&writer.slot->start, position);
            Store64(&writer.slot->end, position);
            start = position;
        }
        else {
            writer.Put(end, NULL, static_cast<UINT32>(drift));
        }
    }
    LONGLONG newEnd = position + count;
    if (newEnd - start > static_cast<LONGLONG>(TAP_RING_FRAMES)) Store64(&writer.slot->start, newEnd - TAP_RING_FRAMES);
    writer.Put(position, &output[0], count);
    Store64(&writer.slot->end, newEnd);
}
void LoopbackTap::Stop() {
    if (!writer.slot) return;
    LONGLONG now = TapNow();
    if (Load64(&writer.slot->end) > now) {
        Store64(&writer.slot->end, std::max(now, Load64(&writer.slot->start)));
    }
}


static const LONGLONG FLUSH_DELAY = TAP_RATE / 100;

LoopbackMixer::LoopbackMixer() : running(false), active(false), flushed(0) {
    InitializeCriticalSection(&cs);
}
LoopbackMixer* LoopbackMixer::Get() {
    // Never deleted: applications release their buffers as late as in their own exit handlers.
    static LoopbackMixer* volatile instance = NULL;
    if (!instance) {
        LoopbackMixer* created = new LoopbackMixer();
        if (InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(const_cast<LoopbackMixer**>(&instance)), created, NULL) != NULL) {
            DeleteCriticalSection(&created->cs);
            delete created;
        }
    }
    return instance;
}
void LoopbackMixer::Add(TapSource* source) {
    EnterCriticalSection(&cs);
    sources.push_back(source);
    if (!running) {
        HANDLE thread = CreateThread(NULL, 0, Thread, this, 0, NULL);
        if (thread) {
            running = true;
            SetThreadPriority(thread, THREAD_PRIORITY_TIME_CRITICAL);
            CloseHandle(thread);
        }
    }
    LeaveCriticalSection(&cs);
}
void LoopbackMixer::Remove(TapSource* source) {
    // At process exit the thread is gone and may have left the lock taken.
    typedef BOOLEAN (NTAPI *ShutdownProc)(void);
    static ShutdownProc shutdown = reinterpret_cast<ShutdownProc>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlDllShutdownInProgress"));
    bool lock = !shutdown || !shutdown();
    if (lock) EnterCriticalSection(&cs);
    sources.erase(std::remove(sources.begin(), sources.end(), source), sources.end());
    if (lock) LeaveCriticalSection(&cs);
}
void LoopbackMixer::Flush(LONGLONG to) {
    if (to - flushed > static_cast<LONGLONG>(TAP_RING_FRAMES / 2) || flushed == 0) {
        std::fill(ring.begin(), ring.end(), 0.0f);
        flushed = to;
        Store64(&writer.slot->start, to);
        Store64(&writer.slot->end, to);
        return;
    }
    while (flushed < to) {
        UINT32 offset = static_cast<UINT32>(flushed) & (TAP_RING_FRAMES - 1);
        UINT32 count = static_cast<UINT32>(std::min<LONGLONG>(to - flushed, TAP_RING_FRAMES - offset));
        LONGLONG end = flushed + count;
        if (end - Load64(&writer.slot->start) > static_cast<LONGLONG>(TAP_RING_FRAMES)) Store64(&writer.slot->start, end - TAP_RING_FRAMES);
        writer.Put(flushed, &ring[offset * TAP_CHANNELS], count);
        std::fill(ring.begin() + offset * TAP_CHANNELS, ring.begin() + (offset + count) * TAP_CHANNELS, 0.0f);
        flushed = end;
        Store64(&writer.slot->end, end);
    }
}
void LoopbackMixer::Tick() {
    if (!active) {
        ring.assign(TAP_RING_FRAMES * TAP_CHANNELS, 0.0f);
        flushed = 0;
        for (size_t i = 0; i < sources.size(); ++i) sources[i]->end = 0;
        active = true;
    }
    if (flushed == 0) Flush(TapNow() - FLUSH_DELAY);
    TapBlock block;
    vector<float> output;
    for (size_t i = 0; i < sources.size(); ++i) {
        TapSource* s = sources[i];
        if (!s->Read(block) || block.frames == 0) continue;
        LONGLONG target = TapNow() + block.padding * TAP_RATE / static_cast<LONGLONG>(block.format.Format.nSamplesPerSec);
        LONGLONG drift = target - s->end;
        // Too much data for the time that passed: leave some out, the sums cannot be taken back.
        s->skipping = s->end != 0 && drift < (s->skipping ? -TAP_MAX_DRIFT / 2 : -TAP_MAX_DRIFT);
        if (s->skipping) continue;
        bool jump = s->end == 0 || drift > TAP_MAX_DRIFT;
        s->resampler.Convert(&block.data[0], block.format, block.frames, block.left, block.right, drift, jump, output);
        LONGLONG position = jump ? target : s->end;
        s->end = position + static_cast<LONGLONG>(output.size() / TAP_CHANNELS);
        if (s->end - flushed > static_cast<LONGLONG>(TAP_RING_FRAMES)) continue;
        for (size_t k = 0; k + 1 < output.size(); k += TAP_CHANNELS, ++position) {
            if (position < flushed) continue;
            float* d = &ring[(static_cast<UINT32>(position) & (TAP_RING_FRAMES - 1)) * TAP_CHANNELS];
            d[0] += output[k];
            d[1] += output[k + 1];
        }
    }
    Flush(TapNow() - FLUSH_DELAY);
}
DWORD WINAPI LoopbackMixer::Thread(LPVOID param) {
    LoopbackMixer* self = static_cast<LoopbackMixer*>(param);
    for (;;) {
        EnterCriticalSection(&self->cs);
        if (self->sources.empty()) {
            self->writer.Detach();
            self->active = self->running = false;
            LeaveCriticalSection(&self->cs);
            return 0;
        }
        bool wasAttached = self->writer.slot != NULL;
        if (self->writer.Attach()) {
            if (!wasAttached) self->active = false;
            self->Tick();
        }
        else {
            self->active = false;
        }
        bool active = self->active;
        LeaveCriticalSection(&self->cs);
        Sleep(active ? 10 : RETRY_INTERVAL);
    }
}
