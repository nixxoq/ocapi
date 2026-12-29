// process_loopback.cpp
#include <algorithm>
#include <map>
#include <new>
#include <vector>
#include "wrapper.h"
#include "process_loopback.h"
#include <tlhelp32.h>
#include <mmsystem.h>
using std::vector;

static const LONGLONG READ_DELAY = TAP_RATE / 25; // lets a late writer catch up

// audioclientactivationparams.h, absent in older SDKs
struct ProcessLoopbackParams {
    DWORD activationType; // 1 = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK
    DWORD targetProcessId;
    DWORD mode; // 0 = only the target process tree, 1 = everything else
};

// Tells which processes are recorded: a process tree, or all but this tree.
class ProcessFilter {
public:
    ProcessFilter(DWORD target, bool exclude) : target(target), exclude(exclude), updated(0) {}
    bool Accepts(DWORD pid) {
        if (parents.empty() || GetTickCount() - updated > 1000) Update();
        bool inTree = false;
        for (int depth = 0; depth < 64 && pid != 0; ++depth) {
            if (pid == target) {
                inTree = true;
                break;
            }
            std::map<DWORD, DWORD>::const_iterator it = parents.find(pid);
            if (it == parents.end()) break;
            pid = it->second;
        }
        return inTree != exclude;
    }
    bool Exists(DWORD pid) const {
        return parents.empty() || parents.count(pid) != 0;
    }
private:
    void Update() {
        updated = GetTickCount();
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snapshot == INVALID_HANDLE_VALUE) return;
        parents.clear();
        PROCESSENTRY32W entry;
        entry.dwSize = sizeof(entry);
        for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
            parents[entry.th32ProcessID] = entry.th32ParentProcessID;
        }
        CloseHandle(snapshot);
    }
    DWORD target;
    bool exclude;
    DWORD updated;
    std::map<DWORD, DWORD> parents;
};

class ProcessLoopbackClient final : public IAudioClient, public IAudioCaptureClient {
public:
    ProcessLoopbackClient(DWORD target, bool exclude) : ref(1), marshal(NULL), filter(target, exclude), section(NULL), view(NULL), rate(0), bufferFrames(0), packetFrames(0), readBase(0), readFrames(0), deliveredFrames(0), discontinuity(false), locked(false), started(false), eventDriven(false), clientEvent(NULL), stopEvent(NULL), thread(NULL) {
        InitializeCriticalSection(&cs);
        CoCreateFreeThreadedMarshaler(static_cast<IAudioClient*>(this), &marshal);
        InterlockedIncrement(&g_objects);
    }
    HRESULT __stdcall QueryInterface(REFIID iid, void** ppv) {
        if (ppv == NULL) return E_POINTER;
        *ppv = NULL;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IAudioClient)) *ppv = static_cast<IAudioClient*>(this);
        else if (iid == __uuidof(IAudioCaptureClient)) *ppv = static_cast<IAudioCaptureClient*>(this);
        else if (iid == IID_IMarshal && marshal) return marshal->QueryInterface(iid, ppv);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG __stdcall AddRef() {
        return InterlockedIncrement(&ref);
    }
    ULONG __stdcall Release() {
        ULONG newRef = InterlockedDecrement(&ref);
        if (newRef == 0) delete this;
        return newRef;
    }

    // IAudioClient. The native client answers E_NOTIMPL where there is no device to ask.
    HRESULT __stdcall Initialize(AUDCLNT_SHAREMODE shareMode, DWORD flags, REFERENCE_TIME bufferDuration, REFERENCE_TIME, const WAVEFORMATEX* pFormat, LPCGUID) {
        if (pFormat == NULL) return E_POINTER;
        if (shareMode != AUDCLNT_SHAREMODE_SHARED || !(flags & AUDCLNT_STREAMFLAGS_LOOPBACK)) return E_INVALIDARG;
        Lock lock(cs);
        if (rate != 0) return AUDCLNT_E_ALREADY_INITIALIZED;
        ZeroMemory(&format, sizeof(format));
        if (pFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            if (pFormat->cbSize < sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) return E_INVALIDARG;
            format = *reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(pFormat);
        }
        else {
            format.Format = *pFormat;
            format.SubFormat = pFormat->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
        }
        const WAVEFORMATEX& f = format.Format;
        bool isFloat = IsEqualGUID(format.SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0;
        if (!isFloat && !IsEqualGUID(format.SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
        if (isFloat ? f.wBitsPerSample != 32 : (f.wBitsPerSample != 8 && f.wBitsPerSample != 16 && f.wBitsPerSample != 24 && f.wBitsPerSample != 32)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
        if (f.nChannels == 0 || f.nChannels > 8 || f.nSamplesPerSec < 8000 || f.nSamplesPerSec > 192000 || f.nBlockAlign != f.nChannels * f.wBitsPerSample / 8) return AUDCLNT_E_UNSUPPORTED_FORMAT;
        HRESULT hr = OpenSection();
        if (FAILED(hr)) return hr;
        eventDriven = (flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) != 0;
        packetFrames = f.nSamplesPerSec / 100;
        // Clients ask for very little and then come late. A big buffer costs no delay, so give at least 200 ms and at
        // most 1 s, which the rings still keep.
        bufferDuration = std::max<REFERENCE_TIME>(2000000, std::min<REFERENCE_TIME>(bufferDuration, 10000000));
        bufferFrames = static_cast<UINT32>(bufferDuration * f.nSamplesPerSec / 10000000);
        packet.resize(packetFrames * f.nBlockAlign);
        rate = f.nSamplesPerSec;
        return S_OK;
    }
    HRESULT __stdcall GetBufferSize(UINT32* frames) {
        if (frames == NULL) return E_POINTER;
        if (rate == 0) return AUDCLNT_E_NOT_INITIALIZED;
        *frames = bufferFrames;
        return S_OK;
    }
    HRESULT __stdcall GetStreamLatency(REFERENCE_TIME* latency) {
        if (latency == NULL) return E_POINTER;
        if (rate == 0) return AUDCLNT_E_NOT_INITIALIZED;
        *latency = READ_DELAY * 10000000 / TAP_RATE;
        return S_OK;
    }
    HRESULT __stdcall GetCurrentPadding(UINT32* frames) {
        if (frames == NULL) return E_POINTER;
        Lock lock(cs);
        if (rate == 0) return AUDCLNT_E_NOT_INITIALIZED;
        *frames = Available();
        return S_OK;
    }
    HRESULT __stdcall IsFormatSupported(AUDCLNT_SHAREMODE, const WAVEFORMATEX*, WAVEFORMATEX**) { return E_NOTIMPL; }
    HRESULT __stdcall GetMixFormat(WAVEFORMATEX**) { return E_NOTIMPL; }
    HRESULT __stdcall GetDevicePeriod(REFERENCE_TIME*, REFERENCE_TIME*) { return E_NOTIMPL; }
    HRESULT __stdcall Start() {
        Lock lock(cs);
        if (rate == 0) return AUDCLNT_E_NOT_INITIALIZED;
        if (started) return AUDCLNT_E_NOT_STOPPED;
        if (eventDriven) {
            if (!clientEvent) return AUDCLNT_E_EVENTHANDLE_NOT_SET;
            stopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
            thread = stopEvent ? CreateThread(NULL, 0, EventThread, this, 0, NULL) : NULL;
            if (!thread) {
                if (stopEvent) CloseHandle(stopEvent);
                stopEvent = NULL;
                return E_OUTOFMEMORY;
            }
        }
        Restart(TapNow() - READ_DELAY);
        started = true;
        return S_OK;
    }
    HRESULT __stdcall Stop() {
        EnterCriticalSection(&cs);
        if (rate == 0) {
            LeaveCriticalSection(&cs);
            return AUDCLNT_E_NOT_INITIALIZED;
        }
        HRESULT hr = started ? S_OK : S_FALSE;
        started = false;
        HANDLE oldThread = thread, oldEvent = stopEvent;
        thread = stopEvent = NULL;
        LeaveCriticalSection(&cs);
        if (oldThread) {
            SetEvent(oldEvent);
            WaitForSingleObject(oldThread, INFINITE);
            CloseHandle(oldThread);
            CloseHandle(oldEvent);
        }
        return hr;
    }
    HRESULT __stdcall Reset() {
        Lock lock(cs);
        if (rate == 0) return AUDCLNT_E_NOT_INITIALIZED;
        if (started) return AUDCLNT_E_NOT_STOPPED;
        if (locked) return AUDCLNT_E_BUFFER_OPERATION_PENDING;
        deliveredFrames = 0;
        return S_OK;
    }
    HRESULT __stdcall SetEventHandle(HANDLE event) {
        if (event == NULL) return E_INVALIDARG;
        Lock lock(cs);
        if (rate == 0) return AUDCLNT_E_NOT_INITIALIZED;
        if (!eventDriven) return AUDCLNT_E_EVENTHANDLE_NOT_EXPECTED;
        clientEvent = event;
        return S_OK;
    }
    HRESULT __stdcall GetService(REFIID riid, void** ppv) {
        if (ppv == NULL) return E_POINTER;
        *ppv = NULL;
        if (rate == 0) return AUDCLNT_E_NOT_INITIALIZED;
        if (riid != __uuidof(IAudioCaptureClient)) return E_NOINTERFACE;
        return QueryInterface(riid, ppv);
    }

    // IAudioCaptureClient, always in packets of 10 ms
    HRESULT __stdcall GetBuffer(BYTE** data, UINT32* frames, DWORD* flags, UINT64* devicePosition, UINT64* qpcPosition) {
        if (data == NULL || frames == NULL || flags == NULL) return E_POINTER;
        *data = NULL;
        *frames = 0;
        *flags = 0;
        Lock lock(cs);
        if (locked) return AUDCLNT_E_OUT_OF_ORDER;
        if (Available() < packetFrames) return AUDCLNT_S_BUFFER_EMPTY;
        if (!Mix()) *flags |= AUDCLNT_BUFFERFLAGS_SILENT;
        if (discontinuity) *flags |= AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY;
        *data = &packet[0];
        *frames = packetFrames;
        if (devicePosition) *devicePosition = deliveredFrames;
        if (qpcPosition) {
            LONGLONG position = readBase + readFrames * TAP_RATE / rate;
            *qpcPosition = position / TAP_RATE * 10000000 + position % TAP_RATE * 10000000 / TAP_RATE;
        }
        locked = true;
        return S_OK;
    }
    HRESULT __stdcall ReleaseBuffer(UINT32 frames) {
        Lock lock(cs);
        if (!locked) return frames ? AUDCLNT_E_OUT_OF_ORDER : S_OK;
        if (frames != 0 && frames != packetFrames) return AUDCLNT_E_INVALID_SIZE;
        locked = false;
        if (frames) {
            readFrames += frames;
            deliveredFrames += frames;
            discontinuity = false;
        }
        return S_OK;
    }
    HRESULT __stdcall GetNextPacketSize(UINT32* frames) {
        if (frames == NULL) return E_POINTER;
        Lock lock(cs);
        if (rate == 0) return AUDCLNT_E_NOT_INITIALIZED;
        *frames = Available() >= packetFrames ? packetFrames : 0;
        return S_OK;
    }
private:
    struct Lock {
        Lock(CRITICAL_SECTION& cs) : cs(cs) { EnterCriticalSection(&cs); }
        ~Lock() { LeaveCriticalSection(&cs); }
        CRITICAL_SECTION& cs;
    private:
        Lock(const Lock&);
        Lock& operator=(const Lock&);
    };
    ~ProcessLoopbackClient() {
        Stop();
        if (view) UnmapViewOfFile(view);
        if (section) CloseHandle(section);
        if (marshal) marshal->Release();
        DeleteCriticalSection(&cs);
        InterlockedDecrement(&g_objects);
    }
    HRESULT OpenSection() {
        // Players may run with a restricted token, like the sandboxed processes of browsers.
        SECURITY_DESCRIPTOR sd;
        InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
        SetSecurityDescriptorDacl(&sd, TRUE, NULL, FALSE);
        SECURITY_ATTRIBUTES sa = { sizeof(sa), &sd, FALSE };
        section = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, TAP_VIEW + TAP_SLOTS * TAP_SLOT_VIEW, TAP_NAME);
        if (!section) return HRESULT_FROM_WIN32(GetLastError());
        view = static_cast<BYTE*>(MapViewOfFile(section, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0));
        if (!view) {
            HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
            CloseHandle(section);
            section = NULL;
            return hr;
        }
        KeepAlive();
        return S_OK;
    }
    void KeepAlive() {
        InterlockedExchange(&reinterpret_cast<TapHeader*>(view)->readerTick, static_cast<LONG>(GetTickCount()));
    }
    void Restart(LONGLONG position) {
        readBase = position;
        readFrames = 0;
        discontinuity = true;
    }
    // Frames that can be read now, in the rate of the client.
    UINT32 Available() {
        if (!started) return 0;
        KeepAlive();
        LONGLONG ready = TapNow() - READ_DELAY;
        LONGLONG frames = (ready - readBase) * rate / TAP_RATE - readFrames;
        if (frames > static_cast<LONGLONG>(bufferFrames) && !locked) {
            // The client was late, the oldest part is lost.
            Restart(ready - static_cast<LONGLONG>(bufferFrames) * TAP_RATE / rate);
            frames = bufferFrames;
        }
        return frames < 0 ? 0 : static_cast<UINT32>(std::min<LONGLONG>(frames, bufferFrames));
    }
    // Mixes one packet, false if nothing was playing.
    bool Mix() {
        double step = static_cast<double>(TAP_RATE) / rate;
        // Counted from readBase, so rounding does not add up.
        double first = static_cast<double>(readFrames) * step;
        LONGLONG whole = static_cast<LONGLONG>(first);
        double frac = first - whole;
        LONGLONG begin = readBase + whole;
        UINT32 need = static_cast<UINT32>(frac + packetFrames * step) + 2;
        vector<float> mix(need * TAP_CHANNELS);
        bool any = false;
        for (DWORD i = 0; i < TAP_SLOTS; ++i) {
            TapSlot* slot = reinterpret_cast<TapSlot*>(view + TAP_VIEW + i * TAP_SLOT_VIEW);
            LONG pid = slot->pid;
            if (pid == 0) continue;
            bool accepted = filter.Accepts(static_cast<DWORD>(pid));
            LONGLONG start = Load64(&slot->start), end = Load64(&slot->end);
            if (end + TAP_RATE * 5 < begin && !filter.Exists(static_cast<DWORD>(pid))) {
                // The player died without cleaning up.
                InterlockedCompareExchange(&slot->pid, 0, pid);
                continue;
            }
            if (!accepted) continue;
            LONGLONG from = std::max(begin, start), to = std::min(begin + need, end);
            for (LONGLONG p = from; p < to; ++p) {
                const float* s = slot->data + (static_cast<UINT32>(p) & (TAP_RING_FRAMES - 1)) * TAP_CHANNELS;
                float* d = &mix[static_cast<size_t>(p - begin) * TAP_CHANNELS];
                d[0] += s[0];
                d[1] += s[1];
                any = true;
            }
        }
        UINT32 channels = format.Format.nChannels;
        vector<float> out(packetFrames * channels);
        for (UINT32 i = 0; i < packetFrames; ++i) {
            double position = frac + i * step;
            UINT32 index = static_cast<UINT32>(position);
            float part = static_cast<float>(position - index);
            const float* s = &mix[index * TAP_CHANNELS];
            float left = s[0] * (1.0f - part) + s[2] * part, right = s[1] * (1.0f - part) + s[3] * part;
            // The sum of several streams may be too loud.
            left = std::max(-1.0f, std::min(1.0f, left));
            right = std::max(-1.0f, std::min(1.0f, right));
            if (channels == 1) {
                out[i] = (left + right) * 0.5f;
            }
            else {
                out[i * channels] = left;
                out[i * channels + 1] = right;
            }
        }
        ConvertFromFloat(&out[0], format, &packet[0], packetFrames);
        return any;
    }
    static DWORD WINAPI EventThread(LPVOID param) {
        ProcessLoopbackClient* self = static_cast<ProcessLoopbackClient*>(param);
        HANDLE stop;
        {
            Lock lock(self->cs);
            stop = self->stopEvent;
        }
        if (!stop) return 0;
        timeBeginPeriod(1);
        while (WaitForSingleObject(stop, 5) == WAIT_TIMEOUT) {
            Lock lock(self->cs);
            if (self->Available() >= self->packetFrames) SetEvent(self->clientEvent);
        }
        timeEndPeriod(1);
        return 0;
    }
    LONG ref;
    IUnknown* marshal;
    CRITICAL_SECTION cs;
    ProcessFilter filter;
    HANDLE section;
    BYTE* view;
    WAVEFORMATEXTENSIBLE format;
    UINT32 rate;
    UINT32 bufferFrames;
    UINT32 packetFrames;
    vector<BYTE> packet;
    LONGLONG readBase; // the next packet starts readFrames after this place of the time line
    LONGLONG readFrames;
    UINT64 deliveredFrames;
    bool discontinuity;
    bool locked;
    bool started;
    bool eventDriven;
    HANDLE clientEvent;
    HANDLE stopEvent;
    HANDLE thread;
};

bool IsProcessLoopbackPath(LPCWSTR path) {
    return path != NULL && _wcsicmp(path, L"VAD\\Process_Loopback") == 0;
}
HRESULT CreateProcessLoopbackClient(REFIID riid, const PROPVARIANT* params, void** ppv) {
    if (ppv == NULL) return E_POINTER;
    *ppv = NULL;
    if (params == NULL || params->vt != VT_BLOB || params->blob.cbSize < sizeof(ProcessLoopbackParams) || params->blob.pBlobData == NULL) return E_INVALIDARG;
    ProcessLoopbackParams p;
    memcpy(&p, params->blob.pBlobData, sizeof(p));
    if (p.activationType != 1 || p.mode > 1) return E_INVALIDARG;
    ProcessLoopbackClient* client = new (std::nothrow) ProcessLoopbackClient(p.targetProcessId, p.mode == 1);
    if (client == NULL) return E_OUTOFMEMORY;
    HRESULT hr = client->QueryInterface(riid, ppv);
    client->Release();
    return hr;
}
