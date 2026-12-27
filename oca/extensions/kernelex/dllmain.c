/*++

Copyright (c) 2017 Shorthorn Project

Module Name:

    dllmain.c

Abstract:

    This module initialize Win32 API Base

Author:

    Skulltrail 20-March-2017

Revision History:

--*/


#include "main.h"

static BOOL DllInitialized = FALSE;
PPEB Peb;
HMODULE kernel32_handle = NULL;
ULONG BaseDllTag;

extern BOOL RegInitialize(VOID);
extern BOOL RegCleanup(VOID);
void InitializeCriticalForLocaleInfo();
void init_locale(void);
// fixme: remove this function when the hardcoded "--no-sandbox" value will be removed
VOID NTAPI KernelexHookCreateFileMappingW(VOID);
VOID WINAPI KernelexHookLoadLibraryExW(VOID);

NTSTATUS WINAPI BasepChromeSandboxWorkaround() {
    NTSTATUS Status;
    HANDLE BaseNamedObjectsHandle = NULL;
    HANDLE DirectoryHandle = NULL;
    OBJECT_ATTRIBUTES ObjectAttributes;
    UNICODE_STRING DirectoryName;
    UNICODE_STRING BaseNamedObjectsPath;
    SECURITY_DESCRIPTOR SecurityDescriptor;
    WCHAR BaseNamedObjectsWchar[48];
    WCHAR BaseNamedObjectsUntrustedWchar[64];
    DWORD SessionId;

    if (!ProcessIdToSessionId(GetCurrentProcessId(), &SessionId))
        return STATUS_SUCCESS;

    if (SessionId == 0) {
        RtlInitUnicodeString(&BaseNamedObjectsPath, L"\\BaseNamedObjects");
        RtlInitUnicodeString(&DirectoryName, L"\\BaseNamedObjects\\Untrusted");
    } else {
        swprintf(BaseNamedObjectsWchar, L"\\Sessions\\%lu\\BaseNamedObjects", SessionId);
        swprintf(BaseNamedObjectsUntrustedWchar, L"\\Sessions\\%lu\\BaseNamedObjects\\Untrusted", SessionId);
        RtlInitUnicodeString(&BaseNamedObjectsPath, BaseNamedObjectsWchar);
        RtlInitUnicodeString(&DirectoryName, BaseNamedObjectsUntrustedWchar);
    }

    InitializeObjectAttributes(
        &ObjectAttributes,
        &BaseNamedObjectsPath,
        OBJ_CASE_INSENSITIVE,
        NULL,
        NULL);

    Status = NtOpenDirectoryObject(
        &BaseNamedObjectsHandle,
        DIRECTORY_CREATE_SUBDIRECTORY | DIRECTORY_QUERY,
        &ObjectAttributes);

    if (!NT_SUCCESS(Status))
        return STATUS_SUCCESS;

    Status = RtlCreateSecurityDescriptor(&SecurityDescriptor, SECURITY_DESCRIPTOR_REVISION);
    if (!NT_SUCCESS(Status))
        goto end;

    Status = RtlSetDaclSecurityDescriptor(&SecurityDescriptor, TRUE, NULL, FALSE);
    if (!NT_SUCCESS(Status))
        goto end;

    InitializeObjectAttributes(
        &ObjectAttributes,
        &DirectoryName,
        OBJ_CASE_INSENSITIVE | OBJ_OPENIF,
        NULL,
        &SecurityDescriptor);

    Status = NtCreateDirectoryObject(
        &DirectoryHandle,
        DIRECTORY_ALL_ACCESS,
        &ObjectAttributes);
    if (NT_SUCCESS(Status) && DirectoryHandle != NULL)
        NtClose(DirectoryHandle);

end:
    if (BaseNamedObjectsHandle != NULL)
        NtClose(BaseNamedObjectsHandle);

    return STATUS_SUCCESS;
}

BOOL
WINAPI
BaseDllInitialize(
	HANDLE hDll,
    DWORD dwReason,
    LPVOID lpReserved)
{
	DWORD bufferSize = (MAX_PATH + 30) * sizeof(WCHAR); // MAX_PATH plus 30 characters to have room for all valid setups.
	LPWSTR EnvVar;
	NTSTATUS Status;

    switch (dwReason)
    {
        case DLL_PROCESS_ATTACH:
        {
            /* Insert more dll attach stuff here! */
			kernel32_handle = GetModuleHandleW(L"kernel32");
			InitializeCriticalForLocaleInfo();
			
			//Initialize Locale
			init_locale();
			
			// The NT equalivent of DisableThreadLibraryCalls.() Remove this line when you add THREAD_ATTACH/THREAD_DETACH.
			LdrDisableThreadCalloutsForDll(hDll);
			
			EnvVar = (LPWSTR)HeapAlloc(GetProcessHeap(), 8, bufferSize);
			
			if (EnvVar) {
				// Inject Vista-only LocalAppData and ProgramData environment variables. We have to do this seperately
				// from AppData because some applications store the same files in AppData and LocalAppData.
				if (GetEnvironmentVariableW(L"LOCALAPPDATA", EnvVar, bufferSize) == 0
					|| EnvVar[0] == '\\' // old OCA versions don't put the \, overwrite them anyway.
				) {
					if (GetEnvironmentVariableW(L"USERPROFILE", EnvVar, bufferSize) > 0) {
						// This is the closest thing to LocalAppData.
						wcscat(EnvVar, L"\\Local Settings\\Application Data");
						SetEnvironmentVariableW(L"LOCALAPPDATA", EnvVar);
					}
				}
				
				if (GetEnvironmentVariableW(L"PROGRAMDATA", EnvVar, bufferSize) == 0
					|| EnvVar[0] == '%' // old OCA versions don't put it in the form C:\ProgramData so overwrite it.
				) {
					GetEnvironmentVariableW(L"SYSTEMDRIVE", EnvVar, bufferSize);
					wcscat(EnvVar, L"\\ProgramData");
					SetEnvironmentVariableW(L"PROGRAMDATA", EnvVar);
				}
				
				HeapFree(GetProcessHeap(), 0, EnvVar);
			}
			
            // fixme: remove this function when the hardcoded "--no-sandbox" value will be removed
            KernelexHookCreateFileMappingW();
            KernelexHookLoadLibraryExW();

            Status = BasepChromeSandboxWorkaround();
            if (!NT_SUCCESS(Status))
                DbgPrint("BasepChromeSandboxWorkaround failed with status %i\n", Status);
			
            DllInitialized = TRUE;				
            break;
        }
        case DLL_PROCESS_DETACH:
        {
			DllInitialized = FALSE;
            break;
        }
        default:
            break;
    }

    return TRUE;
}

/***********************************************************************
 *          QuirkIsEnabled3 (kernelex.@)
 */
BOOL WINAPI QuirkIsEnabled3(void *unk1, void *unk2)
{
    static int once;

    if (!once++)
        DbgPrint("(%p, %p) stub!\n", unk1, unk2);
	
    return FALSE;
}