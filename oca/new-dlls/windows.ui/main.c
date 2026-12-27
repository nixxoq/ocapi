/* WinRT Windows.UI Implementation
 *
 * Copyright (C) 2023 Mohamad Al-Jaf
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "initguid.h"
#include "private.h"
#include "winreg.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(ui);

static const char *debugstr_hstring( HSTRING hstr )
{
    const WCHAR *str;
    UINT32 len;

    if (hstr && !((ULONG_PTR)hstr >> 16)) return "(invalid)";
    str = WindowsGetStringRawBuffer( hstr, &len );
    return wine_dbgstr_wn( str, len );
}

HRESULT WINAPI DllGetClassObject( REFCLSID clsid, REFIID riid, void **out )
{
    FIXME( "clsid %s, riid %s, out %p stub!\n", debugstr_guid(clsid), debugstr_guid(riid), out );
    return CLASS_E_CLASSNOTAVAILABLE;
}

HRESULT WINAPI DllGetActivationFactory( HSTRING classid, IActivationFactory **factory )
{
    const WCHAR *buffer = WindowsGetStringRawBuffer( classid, NULL );

    TRACE( "class %s, factory %p.\n", debugstr_hstring(classid), factory );

    *factory = NULL;

    if (!wcscmp( buffer, RuntimeClass_Windows_UI_ViewManagement_AccessibilitySettings ))
        IActivationFactory_QueryInterface( accessibilitysettings_factory, &IID_IActivationFactory, (void **)factory );

    if (!wcscmp( buffer, RuntimeClass_Windows_UI_ViewManagement_UISettings ))
        IActivationFactory_QueryInterface( uisettings_factory, &IID_IActivationFactory, (void **)factory );

    if (!wcscmp( buffer, RuntimeClass_Windows_UI_ViewManagement_UIViewSettings ))
        IActivationFactory_QueryInterface( uiviewsettings_factory, &IID_IActivationFactory, (void **)factory );

    if (!wcscmp( buffer, RuntimeClass_Windows_UI_ViewManagement_InputPane ))
        IActivationFactory_QueryInterface( inputpane_factory, &IID_IActivationFactory, (void **)factory );

    if (*factory) return S_OK;
    return CLASS_E_CLASSNOTAVAILABLE;
}

HRESULT WINAPI DllCanUnloadNow(void)
{
    return S_FALSE;
}

/* Wine generates the registration code from classes.idl, here it is done by hand. */
static const WCHAR class_root[] = L"Software\\Microsoft\\WindowsRuntime\\ActivatableClassId";
static const WCHAR dll_path[] = L"windows.ui.dll";

static const WCHAR *const class_names[] =
{
    RuntimeClass_Windows_UI_ViewManagement_AccessibilitySettings,
    RuntimeClass_Windows_UI_ViewManagement_InputPane,
    RuntimeClass_Windows_UI_ViewManagement_UISettings,
    RuntimeClass_Windows_UI_ViewManagement_UIViewSettings,
};

HRESULT WINAPI DllRegisterServer(void)
{
    LSTATUS status;
    HKEY root, key;
    UINT i;

    if ((status = RegCreateKeyExW( HKEY_LOCAL_MACHINE, class_root, 0, NULL, 0, KEY_CREATE_SUB_KEY, NULL, &root, NULL )))
        return HRESULT_FROM_WIN32( status );

    for (i = 0; !status && i < ARRAYSIZE(class_names); i++)
    {
        if ((status = RegCreateKeyExW( root, class_names[i], 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL ))) break;
        status = RegSetValueExW( key, L"DllPath", 0, REG_SZ, (const BYTE *)dll_path, sizeof(dll_path) );
        RegCloseKey( key );
    }

    RegCloseKey( root );
    return HRESULT_FROM_WIN32( status );
}

HRESULT WINAPI DllUnregisterServer(void)
{
    LSTATUS status;
    HKEY root;
    UINT i;

    if ((status = RegOpenKeyExW( HKEY_LOCAL_MACHINE, class_root, 0, KEY_READ | KEY_WRITE, &root )))
        return status == ERROR_FILE_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32( status );

    for (i = 0; i < ARRAYSIZE(class_names); i++)
        RegDeleteKeyW( root, class_names[i] );

    RegCloseKey( root );
    return S_OK;
}
