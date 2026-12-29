/*
 * mfh264enc_wrapper - ICodecAPI properties for the H.264 encoder MFT of Windows 7
 *
 * The encoder that OCA ships knows only the rate control mode and answers
 * E_NOTIMPL to every other property. Clients written for Windows 8 and later
 * (Discord, WebRTC) treat that as a fatal error. The wrapper keeps the common
 * properties itself and applies them to the encoder.
 *
 * regsvr32 mfh264enc_wrapper.dll registers the encoder and puts the wrapper in
 * front of it, regsvr32 /u leaves the plain encoder registered.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <new>

DEFINE_GUID(CLSID_H264Encoder, 0x6ca50344, 0x051a, 0x4ded, 0x97, 0x79, 0xa4, 0x33, 0x05, 0x16, 0x5e, 0x35);
DEFINE_GUID(IID_CodecApi, 0x901db4c7, 0x31ce, 0x41a2, 0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda);
DEFINE_GUID(LowLatencyMode, 0x9c27891a, 0xed7a, 0x40e1, 0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee);
DEFINE_GUID(GopSize, 0x95f31b26, 0x95a4, 0x41aa, 0x93, 0x03, 0x24, 0x6a, 0x7f, 0xc6, 0xee, 0xf1);
DEFINE_GUID(RateControlMode, 0x1c0608e9, 0x370c, 0x4710, 0x8a, 0x58, 0xcb, 0x61, 0x81, 0xc4, 0x24, 0x23);
DEFINE_GUID(MeanBitRate, 0xf7222374, 0x2144, 0x4815, 0xb5, 0x50, 0xa3, 0x7f, 0x8e, 0x12, 0xee, 0x52);
DEFINE_GUID(MaxBitRate, 0x9651eae4, 0x39b9, 0x4ebf, 0x85, 0xef, 0xd7, 0xf4, 0x44, 0xec, 0x74, 0x65);
DEFINE_GUID(BPictureCount, 0x8d390aac, 0xdc5c, 0x4200, 0xb5, 0x7f, 0x81, 0x4d, 0x04, 0xba, 0xba, 0xb2);
DEFINE_GUID(ForceKeyFrame, 0x398c1b98, 0x8353, 0x475a, 0x9e, 0xf2, 0x8f, 0x26, 0x5d, 0x26, 0x03, 0x45);

// How long the encoder runs before a new bitrate may restart it, in 100 ns units.
// A lower bitrate is more urgent, the network cannot take the old one.
static const LONGLONG LOWER_BITRATE_DELAY = 10000000;
static const LONGLONG HIGHER_BITRATE_DELAY = 50000000;

static HINSTANCE g_instance;
static volatile LONG g_objects;

static HMODULE LoadEncoder()
{
    // The full path, so that a DLL next to the application is not picked up.
    WCHAR path[MAX_PATH + 20];
    UINT length = GetSystemDirectoryW(path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return NULL;
    lstrcatW(path, L"\\mfh264enc.dll");
    return LoadLibraryW(path);
}

static HRESULT CallEncoder(const char* name)
{
    HMODULE module = LoadEncoder();
    if (!module) return HRESULT_FROM_WIN32(GetLastError());
    typedef HRESULT(WINAPI* RegisterFn)();
    RegisterFn fn = reinterpret_cast<RegisterFn>(GetProcAddress(module, name));
    HRESULT hr = fn ? fn() : E_NOINTERFACE;
    FreeLibrary(module);
    return hr;
}

class Lock
{
public:
    Lock(CRITICAL_SECTION* section) : cs(section) { EnterCriticalSection(cs); }
    ~Lock() { LeaveCriticalSection(cs); }

private:
    CRITICAL_SECTION* cs;
};

class Encoder final : public IMFTransform, public ICodecAPI
{
public:
    Encoder(IMFTransform* transform) : refs(1), inner(transform), codec(NULL), input(NULL), output(NULL),
        streaming(false), keyFrame(false), pending(0), frames(0), applied(0), bitrate(0), peak(0), rateMode(0), gop(0), lowLatency(0), started(0)
    {
        InterlockedIncrement(&g_objects);
        InitializeCriticalSection(&cs);
        inner->QueryInterface(IID_CodecApi, reinterpret_cast<void**>(&codec));
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** object)
    {
        if (!object) return E_POINTER;
        *object = NULL;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IMFTransform)) *object = static_cast<IMFTransform*>(this);
        else if (IsEqualIID(riid, IID_CodecApi) && codec) *object = static_cast<ICodecAPI*>(this);
        else return inner->QueryInterface(riid, object);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() { return InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release()
    {
        ULONG count = InterlockedDecrement(&refs);
        if (count == 0) delete this;
        return count;
    }

    // IMFTransform
    STDMETHODIMP GetStreamLimits(DWORD* a, DWORD* b, DWORD* c, DWORD* d) { return inner->GetStreamLimits(a, b, c, d); }
    STDMETHODIMP GetStreamCount(DWORD* in, DWORD* out) { return inner->GetStreamCount(in, out); }
    STDMETHODIMP GetStreamIDs(DWORD ins, DWORD* in, DWORD outs, DWORD* out) { return inner->GetStreamIDs(ins, in, outs, out); }
    STDMETHODIMP GetInputStreamInfo(DWORD id, MFT_INPUT_STREAM_INFO* info) { return inner->GetInputStreamInfo(id, info); }
    STDMETHODIMP GetOutputStreamInfo(DWORD id, MFT_OUTPUT_STREAM_INFO* info) { return inner->GetOutputStreamInfo(id, info); }
    STDMETHODIMP GetAttributes(IMFAttributes** attributes) { return inner->GetAttributes(attributes); }
    STDMETHODIMP GetInputStreamAttributes(DWORD id, IMFAttributes** attributes) { return inner->GetInputStreamAttributes(id, attributes); }
    STDMETHODIMP GetOutputStreamAttributes(DWORD id, IMFAttributes** attributes) { return inner->GetOutputStreamAttributes(id, attributes); }
    STDMETHODIMP DeleteInputStream(DWORD id) { return inner->DeleteInputStream(id); }
    STDMETHODIMP AddInputStreams(DWORD count, DWORD* ids) { return inner->AddInputStreams(count, ids); }
    STDMETHODIMP GetInputAvailableType(DWORD id, DWORD index, IMFMediaType** type) { return inner->GetInputAvailableType(id, index, type); }
    STDMETHODIMP GetOutputAvailableType(DWORD id, DWORD index, IMFMediaType** type) { return inner->GetOutputAvailableType(id, index, type); }
    STDMETHODIMP SetInputType(DWORD id, IMFMediaType* type, DWORD flags)
    {
        Lock lock(&cs);
        HRESULT hr = inner->SetInputType(id, type, flags);
        if (SUCCEEDED(hr) && !(flags & MFT_SET_TYPE_TEST_ONLY)) {
            Replace(&input, type);
            Started();
        }
        return hr;
    }
    STDMETHODIMP SetOutputType(DWORD id, IMFMediaType* type, DWORD flags)
    {
        Lock lock(&cs);
        if (!type) {
            HRESULT hr = inner->SetOutputType(id, type, flags);
            if (SUCCEEDED(hr) && !(flags & MFT_SET_TYPE_TEST_ONLY)) {
                Replace(&output, NULL);
                Started();
            }
            return hr;
        }
        // Since Windows 8 the bitrate may come from MeanBitRate only
        UINT32 rate = 0;
        if (FAILED(type->GetUINT32(MF_MT_AVG_BITRATE, &rate))) rate = bitrate;
        IMFMediaType* copy = NULL;
        HRESULT hr = CopyType(type, rate, &copy);
        if (FAILED(hr)) return hr;
        hr = inner->SetOutputType(id, copy, flags);
        UINT32 profile = 0;
        if (FAILED(hr) && SUCCEEDED(copy->GetUINT32(MF_MT_MPEG2_PROFILE, &profile)) && profile == eAVEncH264VProfile_High) {
            // HACK HACK: the encoder has no High profile. Main is a subset of it, so every
            // decoder that expects High plays the stream, only the compression is worse.
            copy->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
            HRESULT main = inner->SetOutputType(id, copy, flags);
            if (SUCCEEDED(main)) hr = main;
        }
        if (SUCCEEDED(hr) && !(flags & MFT_SET_TYPE_TEST_ONLY)) {
            Replace(&output, copy);
            bitrate = applied = rate;
            Started();
        }
        copy->Release();
        return hr;
    }
    STDMETHODIMP GetInputCurrentType(DWORD id, IMFMediaType** type) { return inner->GetInputCurrentType(id, type); }
    STDMETHODIMP GetOutputCurrentType(DWORD id, IMFMediaType** type) { return inner->GetOutputCurrentType(id, type); }
    STDMETHODIMP GetInputStatus(DWORD id, DWORD* flags) { return inner->GetInputStatus(id, flags); }
    STDMETHODIMP GetOutputStatus(DWORD* flags) { return inner->GetOutputStatus(flags); }
    STDMETHODIMP SetOutputBounds(LONGLONG lower, LONGLONG upper) { return inner->SetOutputBounds(lower, upper); }
    STDMETHODIMP ProcessEvent(DWORD id, IMFMediaEvent* event) { return inner->ProcessEvent(id, event); }
    STDMETHODIMP ProcessMessage(MFT_MESSAGE_TYPE message, ULONG_PTR param)
    {
        Lock lock(&cs);
        HRESULT hr = inner->ProcessMessage(message, param);
        if (message == MFT_MESSAGE_COMMAND_FLUSH) pending = 0;
        return hr;
    }
    STDMETHODIMP ProcessInput(DWORD id, IMFSample* sample, DWORD flags)
    {
        Lock lock(&cs);
        LONGLONG time = 0;
        if (sample) sample->GetSampleTime(&time);
        // Not while the client still has to fetch a frame, a restart would drop it
        if (sample && streaming && pending == 0 && NeedRestart(time)) {
            HRESULT hr = Restart();
            if (FAILED(hr)) return hr;
        }
        HRESULT hr = inner->ProcessInput(id, sample, flags);
        if (SUCCEEDED(hr)) {
            if (!streaming) started = time;
            streaming = true;
            // The first frame after a start is a key frame with SPS and PPS
            if (pending == 0) keyFrame = false;
            pending++;
            frames++;
        }
        return hr;
    }
    STDMETHODIMP ProcessOutput(DWORD flags, DWORD count, MFT_OUTPUT_DATA_BUFFER* samples, DWORD* status)
    {
        Lock lock(&cs);
        HRESULT hr = inner->ProcessOutput(flags, count, samples, status);
        if (SUCCEEDED(hr) && pending > 0) pending--;
        else if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) pending = 0;
        return hr;
    }

    // ICodecAPI
    STDMETHODIMP IsSupported(const GUID* api) { return Find(api) ? S_OK : codec->IsSupported(api); }
    STDMETHODIMP IsModifiable(const GUID* api) { return Find(api) ? S_OK : codec->IsModifiable(api); }
    STDMETHODIMP GetParameterRange(const GUID* api, VARIANT* min, VARIANT* max, VARIANT* step) { return codec->GetParameterRange(api, min, max, step); }
    STDMETHODIMP GetParameterValues(const GUID* api, VARIANT** values, ULONG* count) { return codec->GetParameterValues(api, values, count); }
    STDMETHODIMP GetDefaultValue(const GUID* api, VARIANT* value) { return codec->GetDefaultValue(api, value); }
    STDMETHODIMP GetValue(const GUID* api, VARIANT* value)
    {
        Lock lock(&cs);
        UINT32* field = Find(api);
        if (!field) return codec->GetValue(api, value);
        if (!value) return E_POINTER;
        if (IsEqualGUID(*api, LowLatencyMode)) {
            value->vt = VT_BOOL;
            value->boolVal = *field ? VARIANT_TRUE : VARIANT_FALSE;
        } else {
            value->vt = VT_UI4;
            value->ulVal = *field;
        }
        return S_OK;
    }
    STDMETHODIMP SetValue(const GUID* api, VARIANT* value)
    {
        Lock lock(&cs);
        UINT32* field = Find(api);
        if (!field) return codec->SetValue(api, value);
        if (!value) return E_POINTER;
        UINT32 number;
        if (value->vt == VT_BOOL) number = value->boolVal ? 1 : 0;
        else if (value->vt == VT_UI4 || value->vt == VT_I4) number = value->ulVal;
        else return E_INVALIDARG;
        if (IsEqualGUID(*api, ForceKeyFrame)) {
            if (number) keyFrame = true;
            return S_OK;
        }
        // The encoder never makes B frames
        if (IsEqualGUID(*api, BPictureCount)) return number ? E_INVALIDARG : S_OK;
        if (IsEqualGUID(*api, RateControlMode)) {
            HRESULT hr = codec->SetValue(api, value);
            // HACK HACK: the encoder has only the unconstrained variable and the quality mode.
            // Accept the constant and the peak constrained mode, clients do not work without
            // them, but the encoder keeps the average bitrate only over a longer time.
            bool constrained = number == eAVEncCommonRateControlMode_CBR || number == eAVEncCommonRateControlMode_PeakConstrainedVBR;
            if (FAILED(hr) && !constrained) return hr;
        }
        if (IsEqualGUID(*api, MeanBitRate) && number == 0) return E_INVALIDARG;
        *field = number;
        return S_OK;
    }
    STDMETHODIMP RegisterForEvent(const GUID* api, LONG_PTR data) { return codec->RegisterForEvent(api, data); }
    STDMETHODIMP UnregisterForEvent(const GUID* api) { return codec->UnregisterForEvent(api); }
    STDMETHODIMP SetAllDefaults()
    {
        Lock lock(&cs);
        lowLatency = gop = rateMode = peak = 0;
        bitrate = applied;
        return codec->SetAllDefaults();
    }
    STDMETHODIMP SetValueWithNotify(const GUID* api, VARIANT* value, GUID** changed, ULONG* count)
    {
        if (!Find(api)) return codec->SetValueWithNotify(api, value, changed, count);
        if (changed) *changed = NULL;
        if (count) *count = 0;
        return SetValue(api, value);
    }
    STDMETHODIMP SetAllDefaultsWithNotify(GUID** changed, ULONG* count) { return codec->SetAllDefaultsWithNotify(changed, count); }
    STDMETHODIMP GetAllSettings(IStream* stream) { return codec->GetAllSettings(stream); }
    STDMETHODIMP SetAllSettings(IStream* stream) { return codec->SetAllSettings(stream); }
    STDMETHODIMP SetAllSettingsWithNotify(IStream* stream, GUID** changed, ULONG* count) { return codec->SetAllSettingsWithNotify(stream, changed, count); }

private:
    ~Encoder()
    {
        Replace(&input, NULL);
        Replace(&output, NULL);
        if (codec) codec->Release();
        inner->Release();
        DeleteCriticalSection(&cs);
        InterlockedDecrement(&g_objects);
    }

    // The field that keeps the value of an emulated property
    UINT32* Find(const GUID* api)
    {
        if (!api) return NULL;
        if (IsEqualGUID(*api, LowLatencyMode)) return &lowLatency;
        if (IsEqualGUID(*api, GopSize)) return &gop;
        if (IsEqualGUID(*api, RateControlMode)) return &rateMode;
        if (IsEqualGUID(*api, MeanBitRate)) return &bitrate;
        if (IsEqualGUID(*api, MaxBitRate)) return &peak;
        if (IsEqualGUID(*api, BPictureCount) || IsEqualGUID(*api, ForceKeyFrame)) return &zero;
        return NULL;
    }

    static void Replace(IMFMediaType** field, IMFMediaType* type)
    {
        if (type) type->AddRef();
        if (*field) (*field)->Release();
        *field = type;
    }

    void Started()
    {
        streaming = false;
        pending = 0;
        frames = 0;
        started = 0;
    }

    // HACK HACK: the encoder can neither change the bitrate nor make a key frame on request
    // while it runs. It returns every frame at once and starts in about 10 ms, so start it
    // again instead. The first frame after a start is a key frame with SPS and PPS.
    bool NeedRestart(LONGLONG time) const
    {
        if (keyFrame || (gop && frames >= gop)) return true;
        LONGLONG age = time - started;
        if (age < 0) return bitrate != applied; // the client went back in time
        // Every restart costs a key frame, ignore changes below 10 %
        if (bitrate < applied - applied / 10) return age >= LOWER_BITRATE_DELAY;
        if (bitrate > applied + applied / 10) return age >= HIGHER_BITRATE_DELAY;
        return false;
    }

    HRESULT CopyType(IMFMediaType* type, UINT32 newBitrate, IMFMediaType** copy)
    {
        *copy = NULL;
        HRESULT hr = MFCreateMediaType(copy);
        if (SUCCEEDED(hr)) hr = type->CopyAllItems(*copy);
        if (SUCCEEDED(hr) && newBitrate) hr = (*copy)->SetUINT32(MF_MT_AVG_BITRATE, newBitrate);
        if (FAILED(hr) && *copy) {
            (*copy)->Release();
            *copy = NULL;
        }
        return hr;
    }

    HRESULT Restart()
    {
        if (!input || !output) return S_OK;
        IMFMediaType* type = NULL;
        HRESULT hr = CopyType(output, bitrate, &type);
        if (SUCCEEDED(hr)) {
            inner->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
            hr = inner->SetOutputType(0, type, 0);
            if (SUCCEEDED(hr)) Replace(&output, type);
            else {
                hr = inner->SetOutputType(0, output, 0); // the encoder rejects this bitrate
                bitrate = applied;
            }
        }
        if (type) type->Release();
        if (SUCCEEDED(hr)) hr = inner->SetInputType(0, input, 0);
        if (FAILED(hr)) return hr;
        applied = bitrate;
        inner->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        inner->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        Started();
        return S_OK;
    }

    volatile LONG refs;
    CRITICAL_SECTION cs;
    IMFTransform* inner;
    ICodecAPI* codec;
    IMFMediaType* input;
    IMFMediaType* output;
    bool streaming;   // frames were submitted since the last start
    bool keyFrame;    // the client asked for a key frame
    LONG pending;     // frames submitted and not yet delivered
    DWORD frames;     // since the last start
    UINT32 applied;   // bitrate the encoder runs with
    UINT32 bitrate, peak, rateMode, gop, lowLatency;
    LONGLONG started; // sample time of the first frame since the last start
    UINT32 zero = 0;
};

class Factory final : public IClassFactory
{
public:
    Factory(IClassFactory* factory) : refs(1), inner(factory) { InterlockedIncrement(&g_objects); }
    STDMETHODIMP QueryInterface(REFIID riid, void** object)
    {
        if (!object) return E_POINTER;
        *object = NULL;
        if (!IsEqualIID(riid, IID_IUnknown) && !IsEqualIID(riid, IID_IClassFactory)) return E_NOINTERFACE;
        *object = static_cast<IClassFactory*>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() { return InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release()
    {
        ULONG count = InterlockedDecrement(&refs);
        if (count == 0) delete this;
        return count;
    }
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** object)
    {
        if (!object) return E_POINTER;
        *object = NULL;
        // An aggregated encoder cannot be wrapped
        if (outer) return inner->CreateInstance(outer, riid, object);
        IMFTransform* transform = NULL;
        HRESULT hr = inner->CreateInstance(NULL, IID_IMFTransform, reinterpret_cast<void**>(&transform));
        if (FAILED(hr)) return hr;
        Encoder* encoder = new (std::nothrow) Encoder(transform);
        if (!encoder) {
            transform->Release();
            return E_OUTOFMEMORY;
        }
        hr = encoder->QueryInterface(riid, object);
        encoder->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL lock)
    {
        if (lock) InterlockedIncrement(&g_objects);
        else InterlockedDecrement(&g_objects);
        return S_OK;
    }

private:
    ~Factory()
    {
        inner->Release();
        InterlockedDecrement(&g_objects);
    }
    volatile LONG refs;
    IClassFactory* inner;
};

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        g_instance = instance;
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void** object)
{
    if (!object) return E_POINTER;
    *object = NULL;
    // The encoder stays loaded: its objects may outlive this module's knowledge of them
    static HMODULE module;
    if (!module) module = LoadEncoder();
    if (!module) return CO_E_DLLNOTFOUND;
    typedef HRESULT(WINAPI* GetClassObjectFn)(REFCLSID, REFIID, void**);
    GetClassObjectFn getClassObject = reinterpret_cast<GetClassObjectFn>(GetProcAddress(module, "DllGetClassObject"));
    if (!getClassObject) return CO_E_ERRORINDLL;
    if (!IsEqualCLSID(clsid, CLSID_H264Encoder)) return getClassObject(clsid, riid, object);
    IClassFactory* inner = NULL;
    HRESULT hr = getClassObject(clsid, IID_IClassFactory, reinterpret_cast<void**>(&inner));
    if (FAILED(hr)) return hr;
    Factory* factory = new (std::nothrow) Factory(inner);
    if (!factory) {
        inner->Release();
        return E_OUTOFMEMORY;
    }
    hr = factory->QueryInterface(riid, object);
    factory->Release();
    return hr;
}

STDAPI DllCanUnloadNow()
{
    // Interfaces that QueryInterface passes through belong to the encoder and are not counted here
    return S_FALSE;
}

STDAPI DllRegisterServer()
{
    HRESULT hr = CallEncoder("DllRegisterServer");
    if (FAILED(hr)) return hr;
    WCHAR path[MAX_PATH];
    DWORD length = GetModuleFileNameW(g_instance, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return E_FAIL;
    HKEY key;
    LONG error = RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Classes\\CLSID\\{6CA50344-051A-4DED-9779-A43305165E35}\\InprocServer32", 0, KEY_SET_VALUE, &key);
    if (error == ERROR_SUCCESS) {
        error = RegSetValueExW(key, NULL, 0, REG_SZ, reinterpret_cast<const BYTE*>(path), (length + 1) * sizeof(WCHAR));
        RegCloseKey(key);
    }
    return HRESULT_FROM_WIN32(error);
}

STDAPI DllUnregisterServer()
{
    // Registering the encoder again points its class back to itself
    return CallEncoder("DllRegisterServer");
}
