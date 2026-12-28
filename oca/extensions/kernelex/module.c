/*++

Copyright (c) 2017 Shorthorn Project

Module Name:

    module.c

Abstract:

    This module contains the Win32 Module Management APIs

Author:

    Skulltrail 15-October-2017

Revision History:

--*/

#include "main.h"
#include "wine/list.h"
#include <ldrfuncs.h>
#include <umfuncs.h>
#include <stdint.h>

WINE_DEFAULT_DEBUG_CHANNEL(kernel32file);

#define MAXUINT16 ((UINT16)~ ((UINT16)0))

static BOOL oem_file_apis;

static BOOL (WINAPI *pSetSearchPathMode)(DWORD);

/* to keep track of LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE file handles */
struct exclusive_datafile
{
    struct list entry;
    HMODULE     module;
    HANDLE      file;
};
static struct list exclusive_datafile_list = LIST_INIT( exclusive_datafile_list );

#ifdef _M_IX86
typedef struct _PEB32
{
    BOOLEAN InheritedAddressSpace;
    BOOLEAN ReadImageFileExecOptions;
    BOOLEAN BeingDebugged;
    BOOLEAN SpareBool;
    DWORD   Mutant;
    DWORD   ImageBaseAddress;
    DWORD   LdrData;
} PEB32;
#endif

typedef struct _PEB_LDR_DATA32
{
    ULONG        Length;
    BOOLEAN      Initialized;
    DWORD        SsHandle;
    LIST_ENTRY32 InLoadOrderModuleList;
} PEB_LDR_DATA32;

typedef struct _LDR_DATA_TABLE_ENTRY32
{
    LIST_ENTRY32        InLoadOrderModuleList;
    LIST_ENTRY32        InMemoryOrderModuleList;
    LIST_ENTRY32        InInitializationOrderModuleList;
    DWORD               BaseAddress;
    DWORD               EntryPoint;
    ULONG               SizeOfImage;
    UNICODE_STRING32    FullDllName;
    UNICODE_STRING32    BaseDllName;
} LDR_DATA_TABLE_ENTRY32;

struct module_iterator
{
    HANDLE                 process;
    LIST_ENTRY            *head;
    LIST_ENTRY            *current;
    BOOL                   wow64;
    LDR_DATA_TABLE_ENTRY   ldr_module;
    LDR_DATA_TABLE_ENTRY32 ldr_module32;
};

/******************************************************************
 *      load_library_as_datafile
 */
static BOOL load_library_as_datafile( LPCWSTR load_path, DWORD flags, LPCWSTR name, HMODULE *mod_ret )
{
    WCHAR filenameW[MAX_PATH];
    HANDLE mapping, file = INVALID_HANDLE_VALUE;
    HMODULE module = 0;
    DWORD protect = PAGE_READONLY;

    *mod_ret = 0;

    if (flags & LOAD_LIBRARY_AS_IMAGE_RESOURCE) protect |= SEC_IMAGE;

    if (SearchPathW( NULL, name, L".dll", ARRAY_SIZE( filenameW ), filenameW, NULL ))
    {
        file = CreateFileW( filenameW, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, 0, 0 );
    }
    if (file == INVALID_HANDLE_VALUE) return FALSE;

    mapping = CreateFileMappingW( file, NULL, protect, 0, 0, NULL );
    if (!mapping) goto failed;

    module = MapViewOfFile( mapping, FILE_MAP_READ, 0, 0, 0 );
    CloseHandle( mapping );
    if (!module) goto failed;

    if (!(flags & LOAD_LIBRARY_AS_IMAGE_RESOURCE))
    {
        /* make sure it's a valid PE file */
        if (!RtlImageNtHeader( module )) goto failed;
        *mod_ret = (HMODULE)((char *)module + 1); /* set bit 0 for data file module */

        if (flags & LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE)
        {
            struct exclusive_datafile *datafile = HeapAlloc( GetProcessHeap(), 0, sizeof(*datafile) );
            if (!datafile) goto failed;
            datafile->module = *mod_ret;
            datafile->file   = file;
            list_add_head( &exclusive_datafile_list, &datafile->entry );
            TRACE( "delaying close %p for module %p\n", datafile->file, datafile->module );
            return TRUE;
        }
    }
    else *mod_ret = (HMODULE)((char *)module + 2); /* set bit 1 for image resource module */

    CloseHandle( file );
    return TRUE;

failed:
    if (module) UnmapViewOfFile( module );
    CloseHandle( file );
    return FALSE;
}

/******************************************************************
 *      ResolveApiSetFallbackW
 *
 * Inside locked-down Chromium/Opera S-1-0-0 sandboxed renderers, disk opens
 * of physical System32 API-set forwarder DLLs (e.g. api-ms-win-core-realtime-l1-1-1.dll)
 * fail with ERROR_MOD_NOT_FOUND / ERROR_ACCESS_DENIED after LowerToken().
 * On Windows 10 these resolve virtually in-memory with zero filesystem I/O.
 * Only invoked when normal disk loading has already failed.
 */
static HMODULE
ResolveApiSetFallbackW(
    IN LPCWSTR Name)
{
    LPCWSTR Base;
    LPCWSTR Slash;
    LPCWSTR HostDll = NULL;
    HMODULE Mod = NULL;

    if (!Name || !Name[0])
        return NULL;

    Base = Name;
    Slash = wcsrchr(Base, L'\\');
    if (Slash)
        Base = Slash + 1;
    Slash = wcsrchr(Base, L'/');
    if (Slash)
        Base = Slash + 1;

    if (_wcsnicmp(Base, L"api-ms-win-core-winrt-", 22) == 0)
        HostDll = L"combase.dll";
    else if (_wcsnicmp(Base, L"api-ms-win-core-com-", 20) == 0)
        HostDll = L"ole32.dll";
    else if (_wcsnicmp(Base, L"api-ms-win-core-", 16) == 0)
        HostDll = L"kernelex.dll";
    else if (_wcsnicmp(Base, L"api-ms-win-power-", 17) == 0)
        HostDll = L"powrprof.dll";
    else if (_wcsnicmp(Base, L"api-ms-win-security-", 20) == 0)
        HostDll = L"advapi32.dll";
    else if (_wcsnicmp(Base, L"api-ms-win-shcore-", 18) == 0)
        HostDll = L"shcore.dll";

    if (!HostDll)
        return NULL;

    if (GetModuleHandleExW(0, HostDll, &Mod) && Mod)
    {
        SetLastError(ERROR_SUCCESS);
        return Mod;
    }

    return NULL;
}

typedef HMODULE (WINAPI *PFN_LoadLibraryExW)(LPCWSTR, HANDLE, DWORD);
static PFN_LoadLibraryExW g_OrigLoadLibraryExW = NULL;

static HMODULE
WINAPI
LoadLibraryExWDetour(
    LPCWSTR lpLibFileName,
    HANDLE hFile,
    DWORD dwFlags)
{
    HMODULE Mod;

    if (!g_OrigLoadLibraryExW)
        return NULL;

    Mod = g_OrigLoadLibraryExW(lpLibFileName, hFile, dwFlags);
    if (Mod != NULL)
        return Mod;

    if (lpLibFileName && !(dwFlags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE)))
    {
        DWORD SavedErr = GetLastError();
        Mod = ResolveApiSetFallbackW(lpLibFileName);
        if (Mod != NULL)
            return Mod;
        SetLastError(SavedErr);
    }

    return NULL;
}

VOID
WINAPI
KernelexHookLoadLibraryExW(VOID)
{
    HMODULE hK32;
    PBYTE Target;
    SIZE_T CopyLen = 0;
    PVOID Trampoline = NULL;
    SIZE_T RegionSize = 4096;
    PVOID ProtectBase;
    SIZE_T ProtectSize;
    ULONG OldProtect = 0;
    NTSTATUS Status;

    if (g_OrigLoadLibraryExW != NULL)
        return;

    hK32 = GetModuleHandleW(L"kernel32.dll");
    if (!hK32)
        return;

    Target = (PBYTE)GetProcAddress(hK32, "LoadLibraryExW");
    if (!Target || Target == (PBYTE)LoadLibraryExWDetour)
        return;

#if defined(_M_AMD64)
    /* Match Win2003 x64 kernel32!LoadLibraryExW prologue:
     * 4C 8B DC              mov r11, rsp
     * 48 81 EC xx xx xx xx  sub rsp, imm32
     * 49 89 5B xx           mov [r11+imm8], rbx
     */
    if (Target[0] == 0x4C && Target[1] == 0x8B && Target[2] == 0xDC &&
        Target[3] == 0x48 && Target[4] == 0x81 && Target[5] == 0xEC &&
        Target[10] == 0x49 && Target[11] == 0x89 && Target[12] == 0x5B)
    {
        CopyLen = 14;
    }
#elif defined(_M_IX86)
    /* 8B FF 55 8B EC        mov edi, edi / push ebp / mov ebp, esp
     * 68 xx xx xx xx        push imm32 (Win2003 kernel32: SEH frame size, then
     *                       push scope table / call __SEH_prolog)
     * Both are position independent.
     */
    if ((Target[0] == 0x8B && Target[1] == 0xFF && Target[2] == 0x55 &&
         Target[3] == 0x8B && Target[4] == 0xEC) ||
        (Target[0] == 0x68 && Target[5] == 0x68 && Target[10] == 0xE8))
    {
        CopyLen = 5;
    }
#endif

    if (CopyLen == 0)
        return;

    Status = NtAllocateVirtualMemory(NtCurrentProcess(),
                                     &Trampoline,
                                     0,
                                     &RegionSize,
                                     MEM_COMMIT | MEM_RESERVE,
                                     PAGE_EXECUTE_READWRITE);
    if (!NT_SUCCESS(Status) || !Trampoline)
        return;

    RtlCopyMemory(Trampoline, Target, CopyLen);
#if defined(_M_AMD64)
    {
        PBYTE Jmp = (PBYTE)Trampoline + CopyLen;
        ULONG_PTR ResumeAddr = (ULONG_PTR)(Target + CopyLen);
        Jmp[0] = 0xFF;
        Jmp[1] = 0x25;
        Jmp[2] = 0x00;
        Jmp[3] = 0x00;
        Jmp[4] = 0x00;
        Jmp[5] = 0x00;
        RtlCopyMemory(Jmp + 6, &ResumeAddr, sizeof(ResumeAddr));
    }
#elif defined(_M_IX86)
    {
        PBYTE Jmp = (PBYTE)Trampoline + CopyLen;
        LONG Rel = (LONG)((ULONG_PTR)(Target + CopyLen) - ((ULONG_PTR)Jmp + 5));
        Jmp[0] = 0xE9;
        RtlCopyMemory(Jmp + 1, &Rel, sizeof(Rel));
    }
#endif

    NtFlushInstructionCache(NtCurrentProcess(), Trampoline, 32);
    ProtectBase = Trampoline;
    ProtectSize = RegionSize;
    NtProtectVirtualMemory(NtCurrentProcess(), &ProtectBase, &ProtectSize, PAGE_EXECUTE_READ, &OldProtect);

    g_OrigLoadLibraryExW = (PFN_LoadLibraryExW)Trampoline;

    ProtectBase = Target;
    ProtectSize = 16;
    Status = NtProtectVirtualMemory(NtCurrentProcess(), &ProtectBase, &ProtectSize, PAGE_EXECUTE_READWRITE, &OldProtect);
    if (!NT_SUCCESS(Status))
        return;

#if defined(_M_AMD64)
    {
        ULONG_PTR Dest = (ULONG_PTR)LoadLibraryExWDetour;
        Target[0] = 0x48;
        Target[1] = 0xB8;
        RtlCopyMemory(Target + 2, &Dest, sizeof(Dest));
        Target[10] = 0xFF;
        Target[11] = 0xE0;
        Target[12] = 0x90;
        Target[13] = 0x90;
    }
#elif defined(_M_IX86)
    {
        LONG Rel = (LONG)((ULONG_PTR)LoadLibraryExWDetour - ((ULONG_PTR)Target + 5));
        Target[0] = 0xE9;
        RtlCopyMemory(Target + 1, &Rel, sizeof(Rel));
    }
#endif

    NtFlushInstructionCache(NtCurrentProcess(), Target, 16);
    NtProtectVirtualMemory(NtCurrentProcess(), &ProtectBase, &ProtectSize, OldProtect, &OldProtect);
}

/******************************************************************
 *      load_library
 */
static HMODULE load_library( const UNICODE_STRING *libname, DWORD flags )
{
    //const DWORD unsupported_flags = LOAD_IGNORE_CODE_AUTHZ_LEVEL | LOAD_LIBRARY_REQUIRE_SIGNED_TARGET;
    NTSTATUS status;
    HMODULE module;
    WCHAR *load_path, *dummy;

    //if (flags & unsupported_flags) DbgPrint( "load_library :: unsupported flag(s) used %#08x\n", flags );

	status = LdrGetDllPath( libname->Buffer, flags, &load_path, &dummy );
	
	if(!NT_SUCCESS(status)){
		SetLastError(status);
		return 0;
	}

    if (flags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE |
                 LOAD_LIBRARY_AS_IMAGE_RESOURCE))
    {
        ULONG_PTR magic;

        LdrLockLoaderLock( 0, NULL, &magic );
        if (!LdrGetDllHandle( load_path, NULL, (PUNICODE_STRING)libname, &module ))
        {
            LdrAddRefDll( 0, module );
            LdrUnlockLoaderLock( 0, magic );
            goto done;
        }
        if (load_library_as_datafile( load_path, flags, libname->Buffer, &module ))
        {
            LdrUnlockLoaderLock( 0, magic );
            goto done;
        }
        LdrUnlockLoaderLock( 0, magic );
        flags |= DONT_RESOLVE_DLL_REFERENCES; /* Just in case */
        /* Fallback to normal behaviour */
    }

    status = LdrLoadDll( load_path, NULL, libname, &module );
    if (status != STATUS_SUCCESS)
    {
        module = ResolveApiSetFallbackW( libname->Buffer );
        if (!module)
        {
            if (status == STATUS_DLL_NOT_FOUND && (GetVersion() & 0x80000000))
                SetLastError( ERROR_DLL_NOT_FOUND );
            else
                SetLastError( RtlNtStatusToDosError( status ) );
        }
    }
done:
    RtlReleasePath( load_path );
    return module;
}

// /***********************************************************************
 // *           LoadLibraryExW       (KERNEL32.@)
 // *
 // * Unicode version of LoadLibraryExA.
 // */
// HMODULE 
// WINAPI 
// DECLSPEC_HOTPATCH
// LoadLibraryExInternalW(
	// LPCWSTR libnameW, 
	// HANDLE hfile, 
	// DWORD flags
// )
// {
    // UNICODE_STRING      wstr;
    // HMODULE             res;
	
	// //DbgPrint("LoadLibraryExInternalW:: Module Name: %ws\n",libnameW);
	
	// switch(flags){
		// case LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE:
		// case LOAD_LIBRARY_AS_IMAGE_RESOURCE:
		// case LOAD_LIBRARY_SEARCH_APPLICATION_DIR:
		// case LOAD_LIBRARY_SEARCH_DEFAULT_DIRS:
		// case LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR:
		// case LOAD_LIBRARY_SEARCH_SYSTEM32:
		// case LOAD_LIBRARY_SEARCH_USER_DIRS:
			// if (!libnameW)
			// {
				// SetLastError(ERROR_INVALID_PARAMETER);
				// return 0;
			// }
			// RtlInitUnicodeString( &wstr, libnameW );
			// if (wstr.Buffer[wstr.Length/sizeof(WCHAR) - 1] != ' ')
				// return load_library( &wstr, flags );

			// /* Library name has trailing spaces */
			// RtlCreateUnicodeString( &wstr, libnameW );
			// while (wstr.Length > sizeof(WCHAR) &&
				   // wstr.Buffer[wstr.Length/sizeof(WCHAR) - 1] == ' ')
			// {
				// wstr.Length -= sizeof(WCHAR);
			// }
			// wstr.Buffer[wstr.Length/sizeof(WCHAR)] = '\0';
			// res = load_library( &wstr, flags );
			// RtlFreeUnicodeString( &wstr );
			// break;
		// default:
			// return LoadLibraryExW(libnameW, hfile, flags);
			
	// }
	// return res;
// }



/***********************************************************************
 *	LoadLibraryExW   (kernelbase.@)
 */
HMODULE WINAPI DECLSPEC_HOTPATCH LoadLibraryExWInternal( LPCWSTR name, HANDLE file, DWORD flags )
{
    UNICODE_STRING str;
    HMODULE module;

    if (!name)
    {
        SetLastError( ERROR_INVALID_PARAMETER );
        return 0;
    }
    RtlInitUnicodeString( &str, name );
    if (str.Buffer[str.Length/sizeof(WCHAR) - 1] != ' ') return load_library( &str, flags );

    /* library name has trailing spaces */
    RtlCreateUnicodeString( &str, name );
    while (str.Length > sizeof(WCHAR) && str.Buffer[str.Length/sizeof(WCHAR) - 1] == ' ')
        str.Length -= sizeof(WCHAR);

    str.Buffer[str.Length/sizeof(WCHAR)] = 0;
    module = load_library( &str, flags );
    RtlFreeUnicodeString( &str );
    return module;
}


/***********************************************************************
 *           FILE_name_AtoW
 *
 * Convert a file name to Unicode, taking into account the OEM/Ansi API mode.
 *
 * If alloc is FALSE uses the TEB static buffer, so it can only be used when
 * there is no possibility for the function to do that twice, taking into
 * account any called function.
 */
WCHAR *FILE_name_AtoW( LPCSTR name, BOOL alloc )
{
    ANSI_STRING str;
    UNICODE_STRING strW, *pstrW;
    NTSTATUS status;

    RtlInitAnsiString( &str, name );
    pstrW = alloc ? &strW : &NtCurrentTeb()->StaticUnicodeString;
    if (oem_file_apis)
        status = RtlOemStringToUnicodeString( pstrW, &str, alloc );
    else
        status = RtlAnsiStringToUnicodeString( pstrW, &str, alloc );
    if (status == STATUS_SUCCESS) return pstrW->Buffer;

    if (status == STATUS_BUFFER_OVERFLOW)
        SetLastError( ERROR_FILENAME_EXCED_RANGE );
    else
        SetLastError( RtlNtStatusToDosError(status) );
    return NULL;
}

/******************************************************************
 *		LoadLibraryExA          (KERNEL32.@)
 *
 * Load a dll file into the process address space.
 *
 * PARAMS
 *  libname [I] Name of the file to load
 *  hfile   [I] Reserved, must be 0.
 *  flags   [I] Flags for loading the dll
 *
 * RETURNS
 *  Success: A handle to the loaded dll.
 *  Failure: A NULL handle. Use GetLastError() to determine the cause.
 *
 * NOTES
 * The HFILE parameter is not used and marked reserved in the SDK. I can
 * only guess that it should force a file to be mapped, but I rather
 * ignore the parameter because it would be extremely difficult to
 * integrate this with different types of module representations.
 */
HMODULE 
WINAPI 
DECLSPEC_HOTPATCH 
LoadLibraryExAInternal(
	LPCSTR libname, 
	HANDLE hfile, 
	DWORD flags
)
{
    WCHAR *libnameW;

    if (!(libnameW = FILE_name_AtoW( libname, FALSE ))) return 0;
	
	DbgPrint("LoadLibraryExInternalA:: Module Name: %s\n",libname);	
	
    return LoadLibraryExWInternal( libnameW, hfile, flags );
}

/****************************************************************************
 *              AddDllDirectory   (KERNEL32.@)
 */
DLL_DIRECTORY_COOKIE WINAPI AddDllDirectory( const WCHAR *dir )
{
    UNICODE_STRING str;
    void *cookie;
	NTSTATUS Status;

    RtlInitUnicodeString( &str, dir );
	
	Status = LdrAddDllDirectory( &str, &cookie );

	if(!NT_SUCCESS(Status)){
		return NULL;
	}	
	
    return cookie;
}


/****************************************************************************
 *              RemoveDllDirectory   (KERNEL32.@)
 */
BOOL WINAPI RemoveDllDirectory( DLL_DIRECTORY_COOKIE cookie )
{
	NTSTATUS Status;
	
	Status = LdrRemoveDllDirectory( cookie );
	
	if(NT_SUCCESS(Status)){
		return TRUE;
	}else{
		SetLastError(Status);
		return FALSE;
	}
}

/*************************************************************************
 *	SetDefaultDllDirectories   (kernelex.@)
 */
BOOL WINAPI DECLSPEC_HOTPATCH SetDefaultDllDirectories( DWORD flags )
{
	NTSTATUS Status;
	
	Status = LdrSetDefaultDllDirectories( flags );
	
	if(NT_SUCCESS(Status)){
		return TRUE;
	}else{
		SetLastError(Status);
		return FALSE;
	}
}

/*************************************************************************
 *           SetSearchPathMode   (KERNEL32.@)
 */
BOOL WINAPI SetSearchPathMode( DWORD flags )
{
	NTSTATUS Status;
	
	Status = RtlSetSearchPathMode( flags );
		
	if(NT_SUCCESS(Status)){
		return TRUE;
	}else{
		SetLastError(Status);
		return FALSE;
	}	
}

WCHAR szAppInit[KEY_LENGTH];

BOOL
GetDllList()
{
    NTSTATUS Status;
    OBJECT_ATTRIBUTES Attributes;
    BOOL bRet = FALSE;
    BOOL bLoad;
    HANDLE hKey = NULL;
    DWORD dwSize;
    PKEY_VALUE_PARTIAL_INFORMATION kvpInfo = NULL;

    UNICODE_STRING szKeyName = RTL_CONSTANT_STRING(L"\\Registry\\Machine\\Software\\Microsoft\\Windows NT\\CurrentVersion\\Windows");
    UNICODE_STRING szLoadName = RTL_CONSTANT_STRING(L"LoadAppInit_DLLs");
    UNICODE_STRING szDllsName = RTL_CONSTANT_STRING(L"AppInit_DLLs");

    InitializeObjectAttributes(&Attributes, &szKeyName, OBJ_CASE_INSENSITIVE, NULL, NULL);
    Status = NtOpenKey(&hKey, KEY_READ, &Attributes);
    if (NT_SUCCESS(Status))
    {
        dwSize = sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(DWORD);
        kvpInfo = HeapAlloc(GetProcessHeap(), 0, dwSize);
        if (!kvpInfo)
            goto end;

        Status = NtQueryValueKey(hKey,
                                 &szLoadName,
                                 KeyValuePartialInformation,
                                 kvpInfo,
                                 dwSize,
                                 &dwSize);
        if (!NT_SUCCESS(Status))
            goto end;

        RtlMoveMemory(&bLoad,
                      kvpInfo->Data,
                      kvpInfo->DataLength);

        HeapFree(GetProcessHeap(), 0, kvpInfo);
        kvpInfo = NULL;

        if (bLoad)
        {
            Status = NtQueryValueKey(hKey,
                                     &szDllsName,
                                     KeyValuePartialInformation,
                                     NULL,
                                     0,
                                     &dwSize);
            if (Status != STATUS_BUFFER_TOO_SMALL)
                goto end;

            kvpInfo = HeapAlloc(GetProcessHeap(), 0, dwSize);
            if (!kvpInfo)
                goto end;

            Status = NtQueryValueKey(hKey,
                                     &szDllsName,
                                     KeyValuePartialInformation,
                                     kvpInfo,
                                     dwSize,
                                     &dwSize);
            if (NT_SUCCESS(Status))
            {
                LPWSTR lpBuffer = (LPWSTR)kvpInfo->Data;
                if (*lpBuffer != UNICODE_NULL)
                {
                    INT bytesToCopy, nullPos;

                    bytesToCopy = min(kvpInfo->DataLength, KEY_LENGTH * sizeof(WCHAR));

                    if (bytesToCopy != 0)
                    {
                        RtlMoveMemory(szAppInit,
                                      kvpInfo->Data,
                                      bytesToCopy);

                        nullPos = (bytesToCopy / sizeof(WCHAR)) - 1;

                        /* ensure string is terminated */
                        szAppInit[nullPos] = UNICODE_NULL;

                        bRet = TRUE;
                    }
                }
            }
        }
    }

end:
    if (hKey)
        NtClose(hKey);

    if (kvpInfo)
        HeapFree(GetProcessHeap(), 0, kvpInfo);

    return bRet;
}

VOID
WINAPI
LoadAppInitDlls()
{
    szAppInit[0] = UNICODE_NULL;

    if (GetDllList())
    {
        WCHAR buffer[KEY_LENGTH];
        LPWSTR ptr;
		size_t i;

        RtlCopyMemory(buffer, szAppInit, KEY_LENGTH * sizeof(WCHAR) );

		for (i = 0; i < KEY_LENGTH; ++ i)
		{
			if(buffer[i] == L' ' || buffer[i] == L',')
				buffer[i] = 0;
		}

		for (i = 0; i < KEY_LENGTH; )
		{
			if(buffer[i] == 0)
				++ i;
			else
			{
				ptr = buffer + i;
				i += wcslen(ptr);
				LoadLibraryW(ptr);
			}
		}
    }
}

PVOID 
WINAPI 
BasepMapModuleHandle( 	
	HMODULE  	hModule,
	BOOLEAN  	AsDataFile 
)
{
    /* If no handle is provided - use current image base address */
    if (!hModule) return NtCurrentPeb()->ImageBaseAddress;

    /* Check if it's a normal or a datafile one */
    if (LDR_IS_DATAFILE(hModule) && !AsDataFile)
        return NULL;

    /* It'a a normal DLL, just return its handle */
    return hModule;
}

BOOL 
WINAPI 
EnumResourceNamesExW(
	HMODULE hModule, 
	LPCWSTR lpType, 
	ENUMRESNAMEPROCW lpEnumFunc, 
	LONG_PTR lParam, 
	DWORD dwFlags, 
	LANGID LangId
)
{
	return EnumResourceNamesW(hModule, lpType, lpEnumFunc, lParam);
}	

BOOL 
WINAPI 
EnumResourceNamesExA(
	HMODULE hModule, 
	LPCSTR lpType, 
	ENUMRESNAMEPROCA lpEnumFunc, 
	LONG_PTR lParam, 
	DWORD dwFlags, 
	LANGID LangId)
{
	return EnumResourceNamesA(hModule, lpType, lpEnumFunc, lParam);
}	

BOOL WINAPI EnumResourceTypesExA(
  _In_opt_  HMODULE hModule,
  _In_      ENUMRESTYPEPROCA lpEnumFunc,
  _In_      LONG_PTR lParam,
  _In_      DWORD dwFlags,
  _In_      LANGID LangId
)	
{
	return EnumResourceTypesA(hModule, lpEnumFunc, lParam);
}

BOOL WINAPI EnumResourceTypesExW(
  _In_opt_  HMODULE hModule,
  _In_      ENUMRESTYPEPROCW lpEnumFunc,
  _In_      LONG_PTR lParam,
  _In_      DWORD dwFlags,
  _In_      LANGID LangId
)	
{
	return EnumResourceTypesW(hModule, lpEnumFunc, lParam);
}	

static BOOL init_module_iterator( struct module_iterator *iter, HANDLE process )
{
    PROCESS_BASIC_INFORMATION pbi;
    PPEB_LDR_DATA ldr_data;
	NTSTATUS status;

    if (!IsWow64Process( process, &iter->wow64 )) return FALSE;

	status = NtQueryInformationProcess( process, ProcessBasicInformation,
                                                  &pbi, sizeof(pbi), NULL );

    /* get address of PEB */
    if (!NT_SUCCESS(status))
	{
		RtlNtStatusToDosError(status);
        return FALSE;		
	}

    if (is_win64 && iter->wow64)
    {
        PEB_LDR_DATA32 *ldr_data32_ptr;
        DWORD ldr_data32, first_module;
        PEB32 *peb32;

        peb32 = (PEB32 *)(DWORD_PTR)pbi.PebBaseAddress;
#ifdef _M_IX86		
        if (!ReadProcessMemory( process, &peb32->LdrData, &ldr_data32, sizeof(ldr_data32), NULL ))
#else
        if (!ReadProcessMemory( process, &peb32->Ldr, &ldr_data32, sizeof(ldr_data32), NULL ))	
#endif
            return FALSE;
        ldr_data32_ptr = (PEB_LDR_DATA32 *)(DWORD_PTR) ldr_data32;
        if (!ReadProcessMemory( process, &ldr_data32_ptr->InLoadOrderModuleList.Flink,
                                &first_module, sizeof(first_module), NULL ))
            return FALSE;
        iter->head = (LIST_ENTRY *)&ldr_data32_ptr->InLoadOrderModuleList;
        iter->current = (LIST_ENTRY *)(DWORD_PTR)first_module;
        iter->process = process;
        return TRUE;
    }

    /* read address of LdrData from PEB */
    if (!ReadProcessMemory( process, &pbi.PebBaseAddress->Ldr, &ldr_data, sizeof(ldr_data), NULL ))
        return FALSE;

    /* read address of first module from LdrData */
    if (!ReadProcessMemory( process, &ldr_data->InLoadOrderModuleList.Flink,
                            &iter->current, sizeof(iter->current), NULL ))
        return FALSE;

    iter->head = &ldr_data->InLoadOrderModuleList;
    iter->process = process;
    return TRUE;
}


static int module_iterator_next( struct module_iterator *iter )
{
    if (iter->current == iter->head) return 0;

    if (is_win64 && iter->wow64)
    {
        LIST_ENTRY32 *entry32 = (LIST_ENTRY32 *)iter->current;

        if (!ReadProcessMemory( iter->process,
                                CONTAINING_RECORD(entry32, LDR_DATA_TABLE_ENTRY32, InLoadOrderModuleList),
                                &iter->ldr_module32, sizeof(iter->ldr_module32), NULL ))
            return -1;
        iter->current = (LIST_ENTRY *)(DWORD_PTR)iter->ldr_module32.InLoadOrderModuleList.Flink;
        return 1;
    }

    if (!ReadProcessMemory( iter->process,
                            CONTAINING_RECORD(iter->current, LDR_DATA_TABLE_ENTRY, InLoadOrderLinks),
                            &iter->ldr_module, sizeof(iter->ldr_module), NULL ))
         return -1;

    iter->current = iter->ldr_module.InLoadOrderLinks.Flink;
    return 1;
}

/***********************************************************************
 *         K32EnumProcessModules   (kernelex.@)
 */
BOOL WINAPI DECLSPEC_HOTPATCH K32EnumProcessModules( HANDLE process, HMODULE *module,
                                                     DWORD count, DWORD *needed )
{
    struct module_iterator iter;
    DWORD size = 0;
    INT ret;

    if (process == GetCurrentProcess())
    {
        PPEB_LDR_DATA ldr_data = NtCurrentTeb()->ProcessEnvironmentBlock->Ldr;
        PLIST_ENTRY head = &ldr_data->InLoadOrderModuleList;
        PLIST_ENTRY entry = head->Flink;

        if (count && !module)
        {
            SetLastError( ERROR_NOACCESS );
            return FALSE;
        }
        while (entry != head)
        {
            LDR_DATA_TABLE_ENTRY *ldr = CONTAINING_RECORD( entry, LDR_DATA_TABLE_ENTRY, InLoadOrderLinks );
            if (count >= sizeof(HMODULE))
            {
                *module++ = ldr->DllBase;
                count -= sizeof(HMODULE);
            }
            size += sizeof(HMODULE);
            entry = entry->Flink;
        }
        if (!needed)
        {
            SetLastError( ERROR_NOACCESS );
            return FALSE;
        }
        *needed = size;
        return TRUE;
    }

    if (!init_module_iterator( &iter, process )) return FALSE;

    if (count && !module)
    {
        SetLastError( ERROR_NOACCESS );
        return FALSE;
    }

    while ((ret = module_iterator_next( &iter )) > 0)
    {
        if (count >= sizeof(HMODULE))
        {
            if (sizeof(void *) == 8 && iter.wow64)
                *module++ = (HMODULE) (DWORD_PTR)iter.ldr_module32.BaseAddress;
            else
                *module++ = iter.ldr_module.DllBase;
            count -= sizeof(HMODULE);
        }
        size += sizeof(HMODULE);
    }

    if (!needed)
    {
        SetLastError( ERROR_NOACCESS );
        return FALSE;
    }
    *needed = size;
    return ret == 0;
}

/***********************************************************************
 *         K32EnumProcessModulesEx   (kernelex.@)
 */
BOOL WINAPI K32EnumProcessModulesEx( HANDLE process, HMODULE *module, DWORD count,
                                     DWORD *needed, DWORD filter )
{
    FIXME( "(%p, %p, %d, %p, %d) semi-stub\n", process, module, count, needed, filter );
    return K32EnumProcessModules( process, module, count, needed );
}

BOOL
WINAPI
GetWsChangesEx(
     _In_ HANDLE hProcess,
    _Out_writes_bytes_to_(*cb, *cb) PPSAPI_WS_WATCH_INFORMATION_EX lpWatchInfoEx,
    _Inout_ PDWORD cb
    )
{
    // // FIXME( "(%p, %p, %p)\n", process, info, size );
    // // SetLastError( ERROR_CALL_NOT_IMPLEMENTED );
    // // return FALSE;

        // PPSAPI_WS_WATCH_INFORMATION pWatchInfo = NULL;
        // PPSAPI_WS_WATCH_INFORMATION pWatchInfoTerminated;
		// PPSAPI_WS_WATCH_INFORMATION pWatchInfoMax;
        // PPSAPI_WS_WATCH_INFORMATION pNewWatchInfo;
        // DWORD cbWatchInfo = 1024 * sizeof(pWatchInfo[0]);
        // HANDLE ProcessHeap = ((TEB*)NtCurrentTeb())->ProcessEnvironmentBlock->ProcessHeap;
        // LSTATUS lStatus = ERROR_SUCCESS;
		// int i ;
		// DWORD ccWatchInfo;
		// DWORD cbWatchInfoExRequest;
		// DWORD cbBuffer;

        // for (;;)
        // {
            // if (pWatchInfo)
            // {
                // cbWatchInfo *= 2;
            
                // pNewWatchInfo = (PPSAPI_WS_WATCH_INFORMATION)HeapReAlloc(ProcessHeap, 0, pWatchInfo, cbWatchInfo);

                // if (!pNewWatchInfo)
                // {
                    // lStatus = ERROR_OUTOFMEMORY;
                    // break;
                // }

                // pWatchInfo = pNewWatchInfo;
            // }
            // else
            // {
                // pWatchInfo = (PPSAPI_WS_WATCH_INFORMATION)HeapAlloc(ProcessHeap, 0, cbWatchInfo);
                // if (!pWatchInfo)
                // {
                    // lStatus = ERROR_OUTOFMEMORY;
                    // break;
                // }
            // }

            // if (!GetWsChanges(hProcess, pWatchInfo, cbWatchInfo))
            // {
                // lStatus = GetLastError();

                // if (lStatus == ERROR_INSUFFICIENT_BUFFER)
                // {
                    // continue;

                // }
                // else
                // {
                    // break;
                // }
            // }

            // //确定实际个数
            // pWatchInfoMax = (PPSAPI_WS_WATCH_INFORMATION)((byte*)pWatchInfo + cbWatchInfo);
            // pWatchInfoTerminated = pWatchInfo;
            // for (; pWatchInfoTerminated < pWatchInfoMax && pWatchInfoTerminated->FaultingPc != NULL; ++pWatchInfoTerminated);

            // ccWatchInfo = pWatchInfoTerminated - pWatchInfo;

            // cbWatchInfoExRequest = (ccWatchInfo + 1) * sizeof(lpWatchInfoEx[0]);
            // if (cbWatchInfoExRequest > UINT32_MAX)
            // {
                // lStatus = ERROR_FUNCTION_FAILED;
                // break;
            // }

            // cbBuffer = *cb;
            // *cb = (cbWatchInfoExRequest);

            // if (cbBuffer < cbWatchInfoExRequest)
            // {
                // lStatus = ERROR_INSUFFICIENT_BUFFER;
                // break;
            // }


            // //复制到新缓冲区
            // for (i = 0; i != ccWatchInfo; ++i)
            // {
                // lpWatchInfoEx[i].BasicInfo = pWatchInfo[i];
                // lpWatchInfoEx[i].FaultingThreadId = 0;
                // lpWatchInfoEx[i].Flags = 0;
            // }
        
            // //插入终止标记
            // memset(&lpWatchInfoEx[ccWatchInfo], 0, sizeof(PSAPI_WS_WATCH_INFORMATION_EX));//lpWatchInfoEx[ccWatchInfo] = {0};

            // lStatus = ERROR_SUCCESS;
            // break;
        // }

        // if (pWatchInfo)
        // {
            // HeapFree(ProcessHeap, 0, pWatchInfo);
        // }
    
        // if (lStatus == ERROR_SUCCESS)
        // {
            // return TRUE;
        // }
        // else
        // {
            // SetLastError(lStatus);
            // return FALSE;
        // }	
	  NTSTATUS Status;

	  Status = NtQueryInformationProcess(hProcess, ProcessWorkingSetWatchEx, lpWatchInfoEx, *cb, cb); //class is number 0x2A
	  if ( Status >= 0 )                                                                              //Also new to XP/2003.
		return TRUE;
	  RtlSetLastWin32Error(RtlNtStatusToDosError(Status));
	  return FALSE;		
}

int WINAPI LoadStringBaseExW( HINSTANCE hInstance, UINT uID, LPWSTR lpBuffer, 
  int nBufferMax, INT unknown ) {
    if (unknown) {
        // add debug print
        unknown = 0;
    }
    return LoadStringW(hInstance, uID, lpBuffer, nBufferMax);
}