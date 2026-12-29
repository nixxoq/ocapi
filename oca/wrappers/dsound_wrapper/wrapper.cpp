// wrapper.cpp
// dsound_wrapper - lets the process loopback of mmdevapi_wrapper record programs that use DirectSound.
// The original dsound.dll must be renamed to dsoundbase.dll. Primary buffers and everything else go straight to it.
#include <windows.h>
#include <initguid.h>
#include <dsound.h>
#include <cmath>
#include <new>
#include <vector>
#include "../loopback_tap/loopback_tap.h"

static FARPROC Base(const char* name) {
    static HMODULE module = LoadLibraryW(L"dsoundbase.dll");
    return module ? GetProcAddress(module, name) : NULL;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}
// The mixer thread runs code of this DLL, so stay loaded once it is used.
static void PinModule() {
    static LONG pinned = 0;
    HMODULE module;
    if (InterlockedExchange(&pinned, 1) == 0) {
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&PinModule), &module);
    }
}

// Reads what a buffer is about to play. HACK HACK: 3D position and effects are not applied to the recorded sound.
class BufferSource : public TapSource {
public:
    BufferSource(IDirectSoundBuffer* buffer, const WAVEFORMATEXTENSIBLE& format, const BYTE* memory, DWORD size)
        : buffer(buffer), format(format), memory(memory), size(size), next(0), known(false), looping(false), finished(false) {
        InitializeCriticalSection(&cs);
    }
    ~BufferSource() {
        DeleteCriticalSection(&cs);
    }
    // Playback goes on from here, so even the first moments of a sound are not missed.
    void Restart(DWORD position) {
        EnterCriticalSection(&cs);
        next = position - position % format.Format.nBlockAlign;
        known = true;
        looping = finished = false;
        LeaveCriticalSection(&cs);
    }
    virtual bool Read(TapBlock& block) {
        DWORD status = 0, play = 0, write = 0;
        EnterCriticalSection(&cs);
        bool ok = SUCCEEDED(buffer->GetStatus(&status)) && (status & DSBSTATUS_PLAYING) && !(status & DSBSTATUS_BUFFERLOST) && SUCCEEDED(buffer->GetCurrentPosition(&play, &write));
        const UINT32 align = format.Format.nBlockAlign;
        DWORD rate = 0;
        if (FAILED(buffer->GetFrequency(&rate)) || rate == 0) rate = format.Format.nSamplesPerSec;
        if (!ok) {
            // Played to the end since the last call? Then the rest is still missing.
            bool rest = known && !looping && !(status & DSBSTATUS_BUFFERLOST) && next < size && size - next <= rate / 5 * align;
            known = false;
            if (!rest) {
                LeaveCriticalSection(&cs);
                return false;
            }
            Take(block, size - next, rate, 0);
            LeaveCriticalSection(&cs);
            return true;
        }
        if (finished && !(status & DSBSTATUS_LOOPING)) {
            LeaveCriticalSection(&cs);
            return false;
        }
        finished = false;
        play -= play % align;
        write -= write % align;
        DWORD lead = (write + size - play) % size;
        LONGLONG padding = 0;
        if (known) {
            DWORD ahead = (next + size - play) % size, late = (play + size - next) % size;
            if (ahead <= lead) padding = ahead / align;
            else if (late <= rate / 10 * align && late < size / 2) padding = -static_cast<LONGLONG>(late / align);
            else known = false; // the cursor was moved
        }
        if (!known) next = play;
        known = true;
        DWORD bytes = (write + size - next) % size;
        looping = (status & DSBSTATUS_LOOPING) != 0;
        if (!looping && next + bytes >= size) {
            bytes = size - next;
            known = false; // all of it is taken
            finished = true;
        }
        Take(block, bytes, rate, padding);
        LeaveCriticalSection(&cs);
        return true;
    }
    void Stopped() {
        EnterCriticalSection(&cs);
        known = finished = false;
        LeaveCriticalSection(&cs);
    }
private:
    void Take(TapBlock& block, DWORD bytes, DWORD rate, LONGLONG padding) {
        block.data.resize(bytes);
        if (bytes) {
            DWORD first = next + bytes > size ? size - next : bytes;
            memcpy(&block.data[0], memory + next, first);
            if (first < bytes) memcpy(&block.data[first], memory, bytes - first);
        }
        next = (next + bytes) % size;
        block.format = format;
        block.format.Format.nSamplesPerSec = rate;
        block.frames = bytes / format.Format.nBlockAlign;
        block.padding = padding;
        LONG volume = 0, pan = 0;
        if (FAILED(buffer->GetVolume(&volume))) volume = 0;
        if (FAILED(buffer->GetPan(&pan))) pan = 0;
        block.left = Gain(volume - (pan > 0 ? pan : 0));
        block.right = Gain(volume + (pan < 0 ? pan : 0));
    }
    static float Gain(LONG hundredths) {
        return hundredths <= DSBVOLUME_MIN ? 0.0f : static_cast<float>(pow(10.0, hundredths / 2000.0));
    }
    CRITICAL_SECTION cs;
    IDirectSoundBuffer* buffer;
    WAVEFORMATEXTENSIBLE format;
    const BYTE* memory;
    DWORD size;
    DWORD next;
    bool known; // next is valid
    bool looping;
    bool finished; // a sound without loop was read to its end
};

// {B1D0F0A8-...} asks a buffer of this DLL for the original one; answers without AddRef.
static const GUID IID_OriginalBuffer = { 0xb1d0f0a8, 0x61c7, 0x4c55, { 0x8e, 0x2b, 0x37, 0x9d, 0x40, 0x5a, 0xe2, 0x71 } };

class Buffer final : public IDirectSoundBuffer8 {
public:
    // Takes over the reference to the original.
    static IDirectSoundBuffer* Wrap(IDirectSoundBuffer* original) {
        WAVEFORMATEXTENSIBLE format;
        BYTE raw[sizeof(WAVEFORMATEXTENSIBLE) + 64] = {};
        DSBCAPS caps = { sizeof(caps) };
        void* memory = NULL;
        DWORD size = 0;
        if (FAILED(original->GetFormat(reinterpret_cast<WAVEFORMATEX*>(raw), sizeof(raw), NULL)) || !TapFormat(reinterpret_cast<WAVEFORMATEX*>(raw), &format)) return original;
        if (FAILED(original->GetCaps(&caps)) || (caps.dwFlags & DSBCAPS_PRIMARYBUFFER)) return original;
        // HACK HACK: the memory of a buffer stays at one place as long as the buffer exists, so it is read without
        // Lock, which would disturb a Lock of the program.
        if (FAILED(original->Lock(0, 0, &memory, &size, NULL, NULL, DSBLOCK_ENTIREBUFFER))) return original;
        original->Unlock(memory, 0, NULL, 0);
        size -= size % format.Format.nBlockAlign;
        if (!memory || !size) return original;
        Buffer* wrapped = new (std::nothrow) Buffer(original, format, static_cast<BYTE*>(memory), size);
        return wrapped ? reinterpret_cast<IDirectSoundBuffer*>(static_cast<IDirectSoundBuffer8*>(wrapped)) : original;
    }
    static IDirectSoundBuffer* Original(IDirectSoundBuffer* buffer) {
        IDirectSoundBuffer* original = NULL;
        if (buffer && SUCCEEDED(buffer->QueryInterface(IID_OriginalBuffer, reinterpret_cast<void**>(&original))) && original) return original;
        return buffer;
    }
    HRESULT __stdcall QueryInterface(REFIID iid, void** ppv) {
        if (ppv == NULL) return E_INVALIDARG;
        if (IsEqualGUID(iid, IID_OriginalBuffer)) {
            *ppv = original;
            return S_OK;
        }
        if (IsEqualGUID(iid, IID_IUnknown) || IsEqualGUID(iid, IID_IDirectSoundBuffer) || (is8 && IsEqualGUID(iid, IID_IDirectSoundBuffer8))) {
            *ppv = static_cast<IDirectSoundBuffer8*>(this);
            AddRef();
            return S_OK;
        }
        return original->QueryInterface(iid, ppv);
    }
    ULONG __stdcall AddRef() { return InterlockedIncrement(&ref); }
    ULONG __stdcall Release() {
        ULONG newRef = InterlockedDecrement(&ref);
        if (newRef == 0) {
            LoopbackMixer::Get()->Remove(&source);
            original->Release();
            delete this;
        }
        return newRef;
    }
    HRESULT __stdcall GetCaps(LPDSBCAPS caps) { return original->GetCaps(caps); }
    HRESULT __stdcall GetCurrentPosition(LPDWORD play, LPDWORD write) { return original->GetCurrentPosition(play, write); }
    HRESULT __stdcall GetFormat(LPWAVEFORMATEX format, DWORD size, LPDWORD written) { return original->GetFormat(format, size, written); }
    HRESULT __stdcall GetVolume(LPLONG volume) { return original->GetVolume(volume); }
    HRESULT __stdcall GetPan(LPLONG pan) { return original->GetPan(pan); }
    HRESULT __stdcall GetFrequency(LPDWORD frequency) { return original->GetFrequency(frequency); }
    HRESULT __stdcall GetStatus(LPDWORD status) { return original->GetStatus(status); }
    // Only DirectSound itself calls this.
    HRESULT __stdcall Initialize(LPDIRECTSOUND, LPCDSBUFFERDESC) { return DSERR_ALREADYINITIALIZED; }
    HRESULT __stdcall Lock(DWORD offset, DWORD bytes, LPVOID* p1, LPDWORD n1, LPVOID* p2, LPDWORD n2, DWORD flags) { return original->Lock(offset, bytes, p1, n1, p2, n2, flags); }
    HRESULT __stdcall Play(DWORD reserved, DWORD priority, DWORD flags) {
        DWORD status = 0, position = 0;
        bool start = SUCCEEDED(original->GetStatus(&status)) && !(status & DSBSTATUS_PLAYING) && SUCCEEDED(original->GetCurrentPosition(&position, NULL));
        HRESULT hr = original->Play(reserved, priority, flags);
        if (SUCCEEDED(hr) && start) source.Restart(position);
        return hr;
    }
    HRESULT __stdcall SetCurrentPosition(DWORD position) {
        HRESULT hr = original->SetCurrentPosition(position);
        if (SUCCEEDED(hr)) source.Restart(position);
        return hr;
    }
    HRESULT __stdcall SetFormat(LPCWAVEFORMATEX format) { return original->SetFormat(format); }
    HRESULT __stdcall SetVolume(LONG volume) { return original->SetVolume(volume); }
    HRESULT __stdcall SetPan(LONG pan) { return original->SetPan(pan); }
    HRESULT __stdcall SetFrequency(DWORD frequency) { return original->SetFrequency(frequency); }
    HRESULT __stdcall Stop() {
        HRESULT hr = original->Stop();
        source.Stopped();
        return hr;
    }
    HRESULT __stdcall Unlock(LPVOID p1, DWORD n1, LPVOID p2, DWORD n2) { return original->Unlock(p1, n1, p2, n2); }
    HRESULT __stdcall Restore() { return original->Restore(); }
    // Clients get at these only through IDirectSoundBuffer8.
    HRESULT __stdcall SetFX(DWORD count, LPDSEFFECTDESC effects, LPDWORD results) { return Original8()->SetFX(count, effects, results); }
    HRESULT __stdcall AcquireResources(DWORD flags, DWORD count, LPDWORD results) { return Original8()->AcquireResources(flags, count, results); }
    HRESULT __stdcall GetObjectInPath(REFGUID object, DWORD index, REFGUID iid, LPVOID* ppv) { return Original8()->GetObjectInPath(object, index, iid, ppv); }
private:
    Buffer(IDirectSoundBuffer* original, const WAVEFORMATEXTENSIBLE& format, const BYTE* memory, DWORD size) : ref(1), original(original), is8(false), source(original, format, memory, size) {
        IDirectSoundBuffer8* buffer8 = NULL;
        if (SUCCEEDED(original->QueryInterface(IID_IDirectSoundBuffer8, reinterpret_cast<void**>(&buffer8))) && buffer8) {
            is8 = true;
            buffer8->Release();
        }
        PinModule();
        LoopbackMixer::Get()->Add(&source);
    }
    IDirectSoundBuffer8* Original8() { return reinterpret_cast<IDirectSoundBuffer8*>(original); }
    LONG ref;
    IDirectSoundBuffer* original;
    bool is8;
    BufferSource source;
};

class DirectSound final : public IDirectSound8 {
public:
    // Takes over the reference to the original.
    static HRESULT Wrap(IUnknown* original, REFIID iid, void** ppv) {
        DirectSound* wrapped = new (std::nothrow) DirectSound(static_cast<IDirectSound8*>(original));
        if (!wrapped) {
            original->Release();
            return E_OUTOFMEMORY;
        }
        HRESULT hr = wrapped->QueryInterface(iid, ppv);
        wrapped->Release();
        return hr;
    }
    HRESULT __stdcall QueryInterface(REFIID iid, void** ppv) {
        if (ppv == NULL) return E_INVALIDARG;
        if (IsEqualGUID(iid, IID_OcaDirectSoundNoTap)) {
            *ppv = NULL;
            tapped = false;
            return S_FALSE;
        }
        if (IsEqualGUID(iid, IID_IUnknown) || IsEqualGUID(iid, IID_IDirectSound) || (is8 && IsEqualGUID(iid, IID_IDirectSound8))) {
            *ppv = static_cast<IDirectSound8*>(this);
            AddRef();
            return S_OK;
        }
        return original->QueryInterface(iid, ppv);
    }
    ULONG __stdcall AddRef() { return InterlockedIncrement(&ref); }
    ULONG __stdcall Release() {
        ULONG newRef = InterlockedDecrement(&ref);
        if (newRef == 0) {
            original->Release();
            delete this;
        }
        return newRef;
    }
    HRESULT __stdcall CreateSoundBuffer(LPCDSBUFFERDESC desc, LPDIRECTSOUNDBUFFER* buffer, LPUNKNOWN outer) {
        HRESULT hr = original->CreateSoundBuffer(desc, buffer, outer);
        if (SUCCEEDED(hr) && tapped && !(desc->dwFlags & DSBCAPS_PRIMARYBUFFER)) *buffer = Buffer::Wrap(*buffer);
        return hr;
    }
    HRESULT __stdcall GetCaps(LPDSCAPS caps) { return original->GetCaps(caps); }
    HRESULT __stdcall DuplicateSoundBuffer(LPDIRECTSOUNDBUFFER source, LPDIRECTSOUNDBUFFER* duplicate) {
        HRESULT hr = original->DuplicateSoundBuffer(Buffer::Original(source), duplicate);
        if (SUCCEEDED(hr) && tapped) *duplicate = Buffer::Wrap(*duplicate);
        return hr;
    }
    HRESULT __stdcall SetCooperativeLevel(HWND window, DWORD level) { return original->SetCooperativeLevel(window, level); }
    HRESULT __stdcall Compact() { return original->Compact(); }
    HRESULT __stdcall GetSpeakerConfig(LPDWORD config) { return original->GetSpeakerConfig(config); }
    HRESULT __stdcall SetSpeakerConfig(DWORD config) { return original->SetSpeakerConfig(config); }
    HRESULT __stdcall Initialize(LPCGUID device) { return original->Initialize(device); }
    HRESULT __stdcall VerifyCertification(LPDWORD certified) { return original->VerifyCertification(certified); }
private:
    explicit DirectSound(IDirectSound8* original) : ref(1), original(original), is8(false), tapped(true) {
        IDirectSound8* sound8 = NULL;
        if (SUCCEEDED(original->QueryInterface(IID_IDirectSound8, reinterpret_cast<void**>(&sound8))) && sound8) {
            is8 = true;
            sound8->Release();
        }
    }
    LONG ref;
    IDirectSound8* original;
    bool is8;
    bool tapped;
};

class Factory final : public IClassFactory {
public:
    explicit Factory(IClassFactory* original) : ref(1), original(original) {}
    HRESULT __stdcall QueryInterface(REFIID iid, void** ppv) {
        if (ppv == NULL) return E_POINTER;
        if (IsEqualGUID(iid, IID_IUnknown) || IsEqualGUID(iid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = NULL;
        return E_NOINTERFACE;
    }
    ULONG __stdcall AddRef() { return InterlockedIncrement(&ref); }
    ULONG __stdcall Release() {
        ULONG newRef = InterlockedDecrement(&ref);
        if (newRef == 0) {
            original->Release();
            delete this;
        }
        return newRef;
    }
    HRESULT __stdcall CreateInstance(IUnknown* outer, REFIID iid, void** ppv) {
        if (outer) return original->CreateInstance(outer, iid, ppv);
        if (ppv == NULL) return E_POINTER;
        *ppv = NULL;
        IDirectSound* sound = NULL;
        HRESULT hr = original->CreateInstance(NULL, IID_IDirectSound, reinterpret_cast<void**>(&sound));
        return FAILED(hr) ? hr : DirectSound::Wrap(sound, iid, ppv);
    }
    HRESULT __stdcall LockServer(BOOL lock) { return original->LockServer(lock); }
private:
    LONG ref;
    IClassFactory* original;
};

extern "C" {
HRESULT WINAPI wrap_DirectSoundCreate(LPCGUID device, LPDIRECTSOUND* sound, LPUNKNOWN outer) {
    typedef HRESULT (WINAPI *Proc)(LPCGUID, LPDIRECTSOUND*, LPUNKNOWN);
    Proc proc = reinterpret_cast<Proc>(Base("DirectSoundCreate"));
    if (!proc) return DSERR_NODRIVER;
    HRESULT hr = proc(device, sound, outer);
    return FAILED(hr) ? hr : DirectSound::Wrap(*sound, IID_IDirectSound, reinterpret_cast<void**>(sound));
}
HRESULT WINAPI wrap_DirectSoundCreate8(LPCGUID device, LPDIRECTSOUND8* sound, LPUNKNOWN outer) {
    typedef HRESULT (WINAPI *Proc)(LPCGUID, LPDIRECTSOUND8*, LPUNKNOWN);
    Proc proc = reinterpret_cast<Proc>(Base("DirectSoundCreate8"));
    if (!proc) return DSERR_NODRIVER;
    HRESULT hr = proc(device, sound, outer);
    return FAILED(hr) ? hr : DirectSound::Wrap(*sound, IID_IDirectSound8, reinterpret_cast<void**>(sound));
}
HRESULT WINAPI wrap_DirectSoundFullDuplexCreate(LPCGUID captureDevice, LPCGUID renderDevice, LPCDSCBUFFERDESC captureDesc, LPCDSBUFFERDESC renderDesc, HWND window, DWORD level, LPDIRECTSOUNDFULLDUPLEX* duplex, LPDIRECTSOUNDCAPTUREBUFFER8* captureBuffer, LPDIRECTSOUNDBUFFER8* renderBuffer, LPUNKNOWN outer) {
    typedef HRESULT (WINAPI *Proc)(LPCGUID, LPCGUID, LPCDSCBUFFERDESC, LPCDSBUFFERDESC, HWND, DWORD, LPDIRECTSOUNDFULLDUPLEX*, LPDIRECTSOUNDCAPTUREBUFFER8*, LPDIRECTSOUNDBUFFER8*, LPUNKNOWN);
    Proc proc = reinterpret_cast<Proc>(Base("DirectSoundFullDuplexCreate"));
    if (!proc) return DSERR_NODRIVER;
    HRESULT hr = proc(captureDevice, renderDevice, captureDesc, renderDesc, window, level, duplex, captureBuffer, renderBuffer, outer);
    if (SUCCEEDED(hr) && renderBuffer && *renderBuffer) *renderBuffer = reinterpret_cast<IDirectSoundBuffer8*>(Buffer::Wrap(reinterpret_cast<IDirectSoundBuffer*>(*renderBuffer)));
    return hr;
}
HRESULT WINAPI wrap_DllGetClassObject(REFCLSID clsid, REFIID iid, LPVOID* ppv) {
    typedef HRESULT (WINAPI *Proc)(REFCLSID, REFIID, LPVOID*);
    Proc proc = reinterpret_cast<Proc>(Base("DllGetClassObject"));
    if (!proc) return CLASS_E_CLASSNOTAVAILABLE;
    if (!IsEqualGUID(clsid, CLSID_DirectSound) && !IsEqualGUID(clsid, CLSID_DirectSound8)) return proc(clsid, iid, ppv);
    if (ppv == NULL) return E_POINTER;
    *ppv = NULL;
    IClassFactory* original = NULL;
    HRESULT hr = proc(clsid, IID_IClassFactory, reinterpret_cast<void**>(&original));
    if (FAILED(hr)) return hr;
    Factory* factory = new (std::nothrow) Factory(original);
    if (!factory) {
        original->Release();
        return E_OUTOFMEMORY;
    }
    hr = factory->QueryInterface(iid, ppv);
    factory->Release();
    return hr;
}
// Objects of this DLL are not counted, and dsound is loaded once per process anyway.
HRESULT WINAPI wrap_DllCanUnloadNow() {
    return S_FALSE;
}
}
