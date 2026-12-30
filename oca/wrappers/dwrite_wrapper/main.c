/*++

Copyright (c) 2025 Shorthorn Project

Module Name:

    main.c

Abstract:

    Implement DirectWrite wrapper functions

Author:

    Skulltrail 11-September-2025

Revision History:

--*/

#define COBJMACROS

#include <stdarg.h>
#include <math.h>

#include "windef.h"
#include "winbase.h"
#include "winuser.h"

#include "initguid.h"

#include "dwrite_private.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(dwrite);

HMODULE dwrite_module = 0;
static IDWriteFactory7 *shared_factory;
static void release_shared_factory(IDWriteFactory7 *factory);

typedef HRESULT (WINAPI *DirectWriteCreation)(DWRITE_FACTORY_TYPE, REFIID, IUnknown**);

static HMODULE g_backend_module = NULL;
static DirectWriteCreation g_backend_create_factory = NULL;

#define NtCurrentPeb() (NtCurrentTeb()->Peb)

static BOOL HasMainExeExport(LPCSTR targetFunction)
{
    HMODULE hExe = GetModuleHandleW(NULL);
    if (!hExe || !targetFunction)
        return FALSE;

    return GetProcAddress(hExe, targetFunction) != NULL;
}

BOOL ShouldUseDWriteCore(VOID)
{
    if (!IsProcessorFeaturePresent(PF_XMMI64_INSTRUCTIONS_AVAILABLE)) {
        /* A system without SSE2 cannot use DirectWriteCore. */
        return FALSE;
    }

    if (GetModuleHandleW(L"Qt6Core.dll") ||
        HasMainExeExport("CanSetClientBeta") ||
        (HasMainExeExport("IsSandboxedProcess") && HasMainExeExport("GetHandleVerifier"))) {
        return TRUE;
    }

    return FALSE;
}

static DirectWriteCreation ResolveBackendFactory(LPCWSTR dllName)
{
    HMODULE hnd;
    DirectWriteCreation api;

    hnd = GetModuleHandleW(dllName);
    if (!hnd)
        hnd = LoadLibraryW(dllName);
    if (!hnd)
        return NULL;

    api = (DirectWriteCreation)GetProcAddress(hnd, "DWriteCreateFactory");
    if (!api)
        api = (DirectWriteCreation)GetProcAddress(hnd, "DWriteCoreCreateFactory");
    if (!api)
        return NULL;

    g_backend_module = hnd;
    g_backend_create_factory = api;
    return api;
}

static VOID CALLBACK PreloadBackendApc(ULONG_PTR param)
{
    if (!g_backend_create_factory)
        ResolveBackendFactory(L"dwritecore.dll");
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD reason, LPVOID reserved)
{
    switch (reason)
    {
    case DLL_PROCESS_ATTACH:
        dwrite_module = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
        /*
         * Chromium 130+ sandboxed renderers load dwrite.dll before LowerToken()
         * and call DWriteCreateFactory() only after lockdown, when LoadLibraryW
         * cannot open dwritecore.dll from disk. Pre-load dwritecore.dll here
         * while the process still has filesystem access.
         *
         * When the executable imports dwrite.dll statically (reserved is not
         * NULL then, e.g. Electron) other static imports may not be initialized
         * yet, so DllMain of a dependency of dwritecore.dll crashes. Queue an APC
         * to the initial thread instead: it runs when the loader has initialized
         * everything, but before the entry point, so before the lockdown too.
         */
        if (ShouldUseDWriteCore())
        {
            if (!reserved)
                ResolveBackendFactory(L"dwritecore.dll");
            else
                QueueUserAPC(PreloadBackendApc, GetCurrentThread(), 0);
        }
        break;
    case DLL_PROCESS_DETACH:
        break;
    }
    return TRUE;
}

HRESULT
WINAPI
DWriteCreateFactory(DWRITE_FACTORY_TYPE factoryType, REFIID iid, IUnknown **factory)
{
    DirectWriteCreation api = g_backend_create_factory;

    if (!api)
    {
        LPCWSTR dllName = ShouldUseDWriteCore() ? L"dwritecore.dll" : L"dwrgdi.dll";
        api = ResolveBackendFactory(dllName);
        if (!api)
            return HRESULT_FROM_WIN32(GetLastError());
    }

    return api(factoryType, iid, factory);
}