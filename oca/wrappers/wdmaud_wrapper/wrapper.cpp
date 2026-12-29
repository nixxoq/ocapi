// wrapper.cpp
// wdmaud_wrapper - lets the process loopback of mmdevapi_wrapper record programs that use waveOut.
// winmm sends every waveOut call to wdmaud.drv. The original must be renamed to wdmaudbase.dll.
#include <windows.h>
#include <mmsystem.h>
#include <mmddk.h>
#include <algorithm>
#include <deque>
#include <new>
#include <vector>
#include "../loopback_tap/loopback_tap.h"

typedef DWORD (APIENTRY *WodMessage)(UINT id, UINT message, DWORD_PTR user, DWORD_PTR param1, DWORD_PTR param2);
static WodMessage Base() {
    static WodMessage proc = reinterpret_cast<WodMessage>(GetProcAddress(LoadLibraryW(L"wdmaudbase.dll"), "wodMessage"));
    return proc;
}
BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(instance);
    return TRUE;
}

static const LONGLONG READ_AHEAD_MS = 50;

// Keeps copies of the written blocks until they are about to be played.
// HACK HACK: loops (WHDR_BEGINLOOP) are recorded only once.
class WaveSource : public TapSource {
public:
    WaveSource(UINT id, DWORD_PTR user, const WAVEFORMATEXTENSIBLE& format) : id(id), user(user), format(format), lastPosition(0) {
        InitializeCriticalSection(&cs);
        Reset();
    }
    virtual ~WaveSource() {
        DeleteCriticalSection(&cs);
    }
    bool Is(UINT otherId, DWORD_PTR otherUser) const {
        return id == otherId && user == otherUser;
    }
    void Written(const WAVEHDR* header) {
        DWORD bytes = header->dwBufferLength - header->dwBufferLength % format.Format.nBlockAlign;
        // Programs queue seconds ahead, so keep the queue even if nobody records yet.
        DWORD position = 0;
        bool known = Position(&position);
        EnterCriticalSection(&cs);
        if (known) Advance(position);
        while (!blocks.empty() && blocks.front().End() <= played) blocks.pop_front();
        if (bytes) {
            blocks.push_back(Block());
            blocks.back().start = written;
            blocks.back().data.assign(reinterpret_cast<const BYTE*>(header->lpData), reinterpret_cast<const BYTE*>(header->lpData) + bytes);
        }
        written += bytes;
        LeaveCriticalSection(&cs);
    }
    void Reset() {
        EnterCriticalSection(&cs);
        blocks.clear();
        written = played = next = 0;
        lastPosition = 0;
        LeaveCriticalSection(&cs);
    }
    virtual bool Read(TapBlock& out) {
        const UINT32 align = format.Format.nBlockAlign, rate = format.Format.nSamplesPerSec;
        DWORD position;
        if (!Position(&position)) return false;
        EnterCriticalSection(&cs);
        Advance(position);
        if (next < played) next = played - played % align;
        LONGLONG limit = std::min(written, played + rate * READ_AHEAD_MS / 1000 * align);
        while (!blocks.empty() && blocks.front().End() <= next) blocks.pop_front();
        if (!blocks.empty() && next < blocks.front().start) next = std::min(limit, blocks.front().start);
        out.data.clear();
        LONGLONG first = next;
        for (size_t i = 0; i < blocks.size() && next < limit; ++i) {
            const Block& b = blocks[i];
            size_t from = static_cast<size_t>(next - b.start), count = static_cast<size_t>(std::min<LONGLONG>(b.data.size() - from, limit - next));
            count -= count % align;
            if (count == 0) break;
            out.data.insert(out.data.end(), b.data.begin() + from, b.data.begin() + from + count);
            next += count;
        }
        out.padding = (first - played) / static_cast<LONGLONG>(align);
        LeaveCriticalSection(&cs);
        out.frames = static_cast<UINT32>(out.data.size() / align);
        out.format = format;
        out.left = out.right = 1.0f;
        return true;
    }
private:
    struct Block {
        LONGLONG start;
        std::vector<BYTE> data;
        LONGLONG End() const { return start + static_cast<LONGLONG>(data.size()); }
    };
    // Played bytes of the stream
    bool Position(DWORD* position) const {
        MMTIME time;
        time.wType = TIME_BYTES;
        if (Base()(id, WODM_GETPOS, user, reinterpret_cast<DWORD_PTR>(&time), sizeof(time)) != MMSYSERR_NOERROR) return false;
        if (time.wType != TIME_BYTES && time.wType != TIME_SAMPLES) return false;
        *position = time.wType == TIME_BYTES ? time.u.cb : time.u.sample * format.Format.nBlockAlign;
        return true;
    }
    void Advance(DWORD position) {
        // The counter has 32 bits and wraps. A step back is a reset that happens right now.
        LONG step = static_cast<LONG>(position - lastPosition);
        if (step > 0) played += step;
        lastPosition = position;
    }
    CRITICAL_SECTION cs;
    UINT id;
    DWORD_PTR user;
    WAVEFORMATEXTENSIBLE format;
    std::deque<Block> blocks;
    LONGLONG written, played, next; // bytes since the last reset
    DWORD lastPosition;
};

// Open streams. A stream is found by the instance value that wdmaud gave to winmm.
class Streams {
public:
    Streams() { InitializeCriticalSection(&cs); }
    void Add(WaveSource* source) {
        EnterCriticalSection(&cs);
        list.push_back(source);
        LeaveCriticalSection(&cs);
        LoopbackMixer::Get()->Add(source);
    }
    WaveSource* Find(UINT id, DWORD_PTR user, bool remove = false) {
        WaveSource* found = NULL;
        EnterCriticalSection(&cs);
        for (size_t i = 0; i < list.size(); ++i) {
            if (!list[i]->Is(id, user)) continue;
            found = list[i];
            if (remove) list.erase(list.begin() + i);
            break;
        }
        LeaveCriticalSection(&cs);
        return found;
    }
private:
    CRITICAL_SECTION cs;
    std::vector<WaveSource*> list;
};
static Streams& AllStreams() {
    static Streams* streams = new Streams(); // never deleted, see LoopbackMixer::Get
    return *streams;
}

extern "C" DWORD APIENTRY wrap_wodMessage(UINT id, UINT message, DWORD_PTR user, DWORD_PTR param1, DWORD_PTR param2) {
    WodMessage base = Base();
    if (!base) return MMSYSERR_NODRIVER;
    WaveSource* source;
    DWORD result;
    switch (message) {
    case WODM_OPEN: {
        result = base(id, message, user, param1, param2);
        WAVEFORMATEXTENSIBLE format;
        const WAVEFORMATEX* requested = reinterpret_cast<const WAVEFORMATEX*>(reinterpret_cast<const WAVEOPENDESC*>(param1)->lpFormat);
        if (result == MMSYSERR_NOERROR && !(param2 & WAVE_FORMAT_QUERY) && user && TapFormat(requested, &format)) {
            // The mixer thread runs code of this DLL, so it must stay loaded.
            HMODULE module;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&AllStreams), &module);
            source = new (std::nothrow) WaveSource(id, *reinterpret_cast<DWORD_PTR*>(user), format);
            if (source) AllStreams().Add(source);
        }
        return result;
    }
    case WODM_WRITE:
        // Copy first, the program may free the block as soon as it was played.
        source = AllStreams().Find(id, user);
        if (source) source->Written(reinterpret_cast<const WAVEHDR*>(param1));
        return base(id, message, user, param1, param2);
    case WODM_RESET:
        result = base(id, message, user, param1, param2);
        source = AllStreams().Find(id, user);
        if (source && result == MMSYSERR_NOERROR) source->Reset();
        return result;
    case WODM_CLOSE:
        // The instance is invalid after the call, so the mixer must stop asking before it.
        source = AllStreams().Find(id, user, true);
        if (source) LoopbackMixer::Get()->Remove(source);
        result = base(id, message, user, param1, param2);
        if (source) {
            if (result == MMSYSERR_NOERROR) delete source;
            else AllStreams().Add(source); // still playing
        }
        return result;
    }
    return base(id, message, user, param1, param2);
}
