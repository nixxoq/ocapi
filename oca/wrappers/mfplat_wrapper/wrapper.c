/*
 * mfplat_wrapper - functions of Windows 8 and later on top of the mfplat.dll of Windows 7
 *
 * Discord loads all of these functions with GetProcAddress before it creates
 * the software H.264 encoder and gives up if one is missing, even if it does
 * not call it. Everything else is forwarded to mfplatbase.dll by x64.def or x86.def.
 */
#define COBJMACROS
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>

/* The attributes only select the graphics adapter of hardware transforms */
HRESULT WINAPI wrap_MFTEnum2(GUID category, UINT32 flags, const MFT_REGISTER_TYPE_INFO *input,
                        const MFT_REGISTER_TYPE_INFO *output, IMFAttributes *attributes,
                        IMFActivate ***activate, UINT32 *count)
{
    (void)attributes;
    return MFTEnumEx(category, flags, input, output, activate, count);
}

// HACK HACK: no transform of Windows 7 supports Direct3D 11, so there is nothing that could use
// these objects. Fail like Windows does without a suitable device, clients then use system memory.
HRESULT WINAPI wrap_MFCreateDXGIDeviceManager(UINT *token, IUnknown **manager)
{
    if (!token || !manager) return E_POINTER;
    *token = 0;
    *manager = NULL;
    return E_NOTIMPL;
}

HRESULT WINAPI wrap_MFCreateDXGISurfaceBuffer(REFIID riid, IUnknown *surface, UINT subresource,
                                         BOOL bottom_up, IMFMediaBuffer **buffer)
{
    (void)riid; (void)surface; (void)subresource; (void)bottom_up;
    if (!buffer) return E_POINTER;
    *buffer = NULL;
    return E_NOTIMPL;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(instance);
    return TRUE;
}
