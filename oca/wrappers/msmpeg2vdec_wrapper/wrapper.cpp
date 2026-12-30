#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <strmif.h>
#include <mmsystem.h>
#include <new>

DEFINE_GUID(CLSID_H264Decoder, 0x62ce7e72, 0x4c71, 0x4d20, 0xb1, 0x5d, 0x45, 0x28, 0x31, 0xa8, 0x7d, 0x9d);
DEFINE_GUID(IID_CodecApi, 0x901db4c7, 0x31ce, 0x41a2, 0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda);
DEFINE_GUID(LowLatencyMode, 0x9c27891a, 0xed7a, 0x40e1, 0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee);

static const DWORD WAIT_FRAME = 100;
static const DWORD WAIT_SHORT = 2;
static const LONG MAX_MISSES = 5;

static HINSTANCE g_instance;
static volatile LONG g_objects;

static HMODULE LoadDecoder()
{
    WCHAR path[MAX_PATH + 20];
    UINT length = GetSystemDirectoryW(path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return NULL;
    lstrcatW(path, L"\\msmpeg2vdec.dll");
    return LoadLibraryW(path);
}

static HRESULT CallDecoder(const char* name)
{
    HMODULE module = LoadDecoder();
    if (!module) return HRESULT_FROM_WIN32(GetLastError());
    typedef HRESULT(WINAPI* RegisterFn)();
    RegisterFn fn = reinterpret_cast<RegisterFn>(GetProcAddress(module, name));
    HRESULT hr = fn ? fn() : E_NOINTERFACE;
    FreeLibrary(module);
    return hr;
}

class Decoder final : public IMFTransform, public ICodecAPI
{
public:
    Decoder(IMFTransform* transform) : refs(1), inner(transform), codec(NULL), lowLatency(false), wholePictures(false), pending(0), misses(0)
    {
        InterlockedIncrement(&g_objects);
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
    STDMETHODIMP GetStreamIDs(DWORD a, DWORD* b, DWORD c, DWORD* d) { return inner->GetStreamIDs(a, b, c, d); }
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
        HRESULT hr = inner->SetInputType(id, type, flags);
        if (SUCCEEDED(hr) && !(flags & MFT_SET_TYPE_TEST_ONLY)) {
            GUID subtype = { 0 };
            if (type) type->GetGUID(MF_MT_SUBTYPE, &subtype);
            wholePictures = IsEqualGUID(subtype, MFVideoFormat_H264) != 0;
            Reset();
        }
        return hr;
    }
    STDMETHODIMP SetOutputType(DWORD id, IMFMediaType* type, DWORD flags) { return inner->SetOutputType(id, type, flags); }
    STDMETHODIMP GetInputCurrentType(DWORD id, IMFMediaType** type) { return inner->GetInputCurrentType(id, type); }
    STDMETHODIMP GetOutputCurrentType(DWORD id, IMFMediaType** type) { return inner->GetOutputCurrentType(id, type); }
    STDMETHODIMP GetInputStatus(DWORD id, DWORD* flags) { return inner->GetInputStatus(id, flags); }
    STDMETHODIMP GetOutputStatus(DWORD* flags) { return inner->GetOutputStatus(flags); }
    STDMETHODIMP SetOutputBounds(LONGLONG lower, LONGLONG upper) { return inner->SetOutputBounds(lower, upper); }
    STDMETHODIMP ProcessEvent(DWORD id, IMFMediaEvent* event) { return inner->ProcessEvent(id, event); }
    STDMETHODIMP ProcessMessage(MFT_MESSAGE_TYPE message, ULONG_PTR param)
    {
        if (message == MFT_MESSAGE_COMMAND_FLUSH || message == MFT_MESSAGE_COMMAND_DRAIN || message == MFT_MESSAGE_NOTIFY_BEGIN_STREAMING || message == MFT_MESSAGE_NOTIFY_END_OF_STREAM) Reset();
        return inner->ProcessMessage(message, param);
    }
    STDMETHODIMP ProcessInput(DWORD id, IMFSample* sample, DWORD flags)
    {
        if (!sample || !wholePictures || !IsLowLatency()) return inner->ProcessInput(id, sample, flags);
        IMFSample* ended = NULL;
        if (EndPicture(sample, &ended) != S_OK) return inner->ProcessInput(id, sample, flags);
        HRESULT hr = inner->ProcessInput(id, ended, flags);
        ended->Release();
        if (SUCCEEDED(hr)) InterlockedExchange(&pending, 1);
        return hr;
    }
    STDMETHODIMP ProcessOutput(DWORD flags, DWORD count, MFT_OUTPUT_DATA_BUFFER* samples, DWORD* status)
    {
        HRESULT hr = inner->ProcessOutput(flags, count, samples, status);
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT && pending) {
            DWORD limit = misses < MAX_MISSES ? WAIT_FRAME : WAIT_SHORT;
            DWORD start = timeGetTime();
            timeBeginPeriod(1);
            do {
                Sleep(1);
                hr = inner->ProcessOutput(flags, count, samples, status);
            } while (hr == MF_E_TRANSFORM_NEED_MORE_INPUT && timeGetTime() - start < limit);
            timeEndPeriod(1);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                InterlockedExchange(&pending, 0);
                InterlockedIncrement(&misses);
            }
        }
        if (SUCCEEDED(hr)) {
            if (InterlockedExchange(&pending, 0) && misses < MAX_MISSES) InterlockedExchange(&misses, 0);
        }
        return hr;
    }

    // ICodecAPI
    STDMETHODIMP IsSupported(const GUID* api) { return codec->IsSupported(api); }
    STDMETHODIMP IsModifiable(const GUID* api) { return codec->IsModifiable(api); }
    STDMETHODIMP GetParameterRange(const GUID* api, VARIANT* min, VARIANT* max, VARIANT* step) { return codec->GetParameterRange(api, min, max, step); }
    STDMETHODIMP GetParameterValues(const GUID* api, VARIANT** values, ULONG* count) { return codec->GetParameterValues(api, values, count); }
    STDMETHODIMP GetDefaultValue(const GUID* api, VARIANT* value) { return codec->GetDefaultValue(api, value); }
    STDMETHODIMP GetValue(const GUID* api, VARIANT* value) { return codec->GetValue(api, value); }
    STDMETHODIMP SetValue(const GUID* api, VARIANT* value)
    {
        HRESULT hr = codec->SetValue(api, value);
        if (api && value && IsEqualGUID(*api, LowLatencyMode)) {
            bool on = value->vt == VT_BOOL ? value->boolVal != VARIANT_FALSE : value->ulVal != 0;
            if (hr == E_INVALIDARG && value->vt == VT_BOOL) {
                VARIANT number;
                VariantInit(&number);
                number.vt = VT_UI4;
                number.ulVal = on;
                hr = codec->SetValue(api, &number);
            }
            if (SUCCEEDED(hr)) lowLatency = on;
        }
        return hr;
    }
    STDMETHODIMP RegisterForEvent(const GUID* api, LONG_PTR data) { return codec->RegisterForEvent(api, data); }
    STDMETHODIMP UnregisterForEvent(const GUID* api) { return codec->UnregisterForEvent(api); }
    STDMETHODIMP SetAllDefaults()
    {
        lowLatency = false;
        return codec->SetAllDefaults();
    }
    STDMETHODIMP SetValueWithNotify(const GUID* api, VARIANT* value, GUID** changed, ULONG* count) { return codec->SetValueWithNotify(api, value, changed, count); }
    STDMETHODIMP SetAllDefaultsWithNotify(GUID** changed, ULONG* count) { return codec->SetAllDefaultsWithNotify(changed, count); }
    STDMETHODIMP GetAllSettings(IStream* stream) { return codec->GetAllSettings(stream); }
    STDMETHODIMP SetAllSettings(IStream* stream) { return codec->SetAllSettings(stream); }
    STDMETHODIMP SetAllSettingsWithNotify(IStream* stream, GUID** changed, ULONG* count) { return codec->SetAllSettingsWithNotify(stream, changed, count); }

private:
    ~Decoder()
    {
        if (codec) codec->Release();
        inner->Release();
        InterlockedDecrement(&g_objects);
    }

    void Reset()
    {
        InterlockedExchange(&pending, 0);
        InterlockedExchange(&misses, 0);
    }

    bool IsLowLatency()
    {
        if (lowLatency) return true;
        IMFAttributes* attributes = NULL;
        UINT32 value = 0;
        if (SUCCEEDED(inner->GetAttributes(&attributes)) && attributes) {
            attributes->GetUINT32(LowLatencyMode, &value);
            attributes->Release();
        }
        return value != 0;
    }

    static bool HasSlice(const BYTE* data, DWORD length)
    {
        for (DWORD i = 0; i + 3 < length; i++) {
            if (data[i] || data[i + 1] || data[i + 2] != 1) continue;
            BYTE type = data[i + 3] & 31;
            if (type >= 1 && type <= 5) return true;
            i += 2;
        }
        return false;
    }

    static HRESULT EndPicture(IMFSample* sample, IMFSample** result)
    {
        static const BYTE delimiters[] = { 0, 0, 0, 1, 9, 0xF0, 0, 0, 0, 1, 9, 0xF0 };
        IMFMediaBuffer* source = NULL;
        IMFMediaBuffer* target = NULL;
        IMFSample* copy = NULL;
        BYTE* data = NULL;
        BYTE* out = NULL;
        DWORD length = 0;
        HRESULT hr = sample->ConvertToContiguousBuffer(&source);
        if (FAILED(hr)) return hr;
        hr = source->Lock(&data, NULL, &length);
        if (SUCCEEDED(hr)) {
            bool annexB = length > 4 && !data[0] && !data[1] && (data[2] == 1 || (!data[2] && data[3] == 1));
            if (!annexB || length > MAXDWORD - sizeof(delimiters) || !HasSlice(data, length)) hr = S_FALSE;
            if (hr == S_OK) hr = MFCreateMemoryBuffer(length + sizeof(delimiters), &target);
            if (hr == S_OK) hr = target->Lock(&out, NULL, NULL);
            if (hr == S_OK) {
                CopyMemory(out, data, length);
                CopyMemory(out + length, delimiters, sizeof(delimiters));
                target->Unlock();
                hr = target->SetCurrentLength(length + sizeof(delimiters));
            }
            source->Unlock();
        }
        if (hr == S_OK) hr = MFCreateSample(&copy);
        if (hr == S_OK) hr = sample->CopyAllItems(copy);
        if (hr == S_OK) {
            LONGLONG time;
            DWORD flags;
            if (SUCCEEDED(sample->GetSampleTime(&time))) copy->SetSampleTime(time);
            if (SUCCEEDED(sample->GetSampleDuration(&time))) copy->SetSampleDuration(time);
            if (SUCCEEDED(sample->GetSampleFlags(&flags))) copy->SetSampleFlags(flags);
            hr = copy->AddBuffer(target);
        }
        if (target) target->Release();
        source->Release();
        if (hr == S_OK) *result = copy;
        else if (copy) copy->Release();
        return hr;
    }

    volatile LONG refs;
    IMFTransform* inner;
    ICodecAPI* codec;
    bool lowLatency;
    bool wholePictures;
    volatile LONG pending;
    volatile LONG misses;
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
        if (outer) return inner->CreateInstance(outer, riid, object);
        IMFTransform* transform = NULL;
        HRESULT hr = inner->CreateInstance(NULL, IID_IMFTransform, reinterpret_cast<void**>(&transform));
        if (FAILED(hr)) return hr;
        Decoder* decoder = new (std::nothrow) Decoder(transform);
        if (!decoder) {
            transform->Release();
            return E_OUTOFMEMORY;
        }
        hr = decoder->QueryInterface(riid, object);
        decoder->Release();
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
    static HMODULE module;
    if (!module) module = LoadDecoder();
    if (!module) return CO_E_DLLNOTFOUND;
    typedef HRESULT(WINAPI* GetClassObjectFn)(REFCLSID, REFIID, void**);
    GetClassObjectFn getClassObject = reinterpret_cast<GetClassObjectFn>(GetProcAddress(module, "DllGetClassObject"));
    if (!getClassObject) return CO_E_ERRORINDLL;
    if (!IsEqualCLSID(clsid, CLSID_H264Decoder)) return getClassObject(clsid, riid, object);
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
    return S_FALSE;
}

STDAPI DllRegisterServer()
{
    HRESULT hr = CallDecoder("DllRegisterServer");
    if (FAILED(hr)) return hr;
    WCHAR path[MAX_PATH];
    DWORD length = GetModuleFileNameW(g_instance, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return E_FAIL;
    HKEY key;
    LONG error = RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Classes\\CLSID\\{62CE7E72-4C71-4D20-B15D-452831A87D9D}\\InprocServer32", 0, KEY_SET_VALUE, &key);
    if (error == ERROR_SUCCESS) {
        error = RegSetValueExW(key, NULL, 0, REG_SZ, reinterpret_cast<const BYTE*>(path), (length + 1) * sizeof(WCHAR));
        RegCloseKey(key);
    }
    return HRESULT_FROM_WIN32(error);
}

STDAPI DllUnregisterServer()
{
    return CallDecoder("DllRegisterServer");
}
