/*++

Copyright (c) 2026  Shorthorn Project

Module Name:

    hooks.c

Abstract:

    Hooks native functions to implement new features
	
Author:

    Skulltrail 18-July-2021

Revision History:

--*/

#include "main.h"

WINE_DEFAULT_DEBUG_CHANNEL(advapi32_hooks); 

#define REG_NOTIFY_THREAD_AGNOSTIC   0x10000000

// DWORD
// WINAPI
// SetNamedSecurityInfoWNative(
	// LPWSTR pObjectName,
    // SE_OBJECT_TYPE ObjectType,
    // SECURITY_INFORMATION SecurityInfo,
    // PSID psidOwner,
    // PSID psidGroup,
    // PACL pDacl,
    // PACL pSacl
// );

// DWORD
// WINAPI
// SetSecurityInfoNative(
	// HANDLE handle,
    // SE_OBJECT_TYPE ObjectType,
    // SECURITY_INFORMATION SecurityInfo,
    // PSID psidOwner,
    // PSID psidGroup,
    // PACL pDacl,
    // PACL pSacl
// );

// DWORD
// WINAPI
// GetSecurityInfoNative(
	// HANDLE handle,
    // SE_OBJECT_TYPE ObjectType,
    // SECURITY_INFORMATION SecurityInfo,
    // PSID *ppsidOwner,
    // PSID *ppsidGroup,
    // PACL *ppDacl,
    // PACL *ppSacl,
    // PSECURITY_DESCRIPTOR *ppSecurityDescriptor
// );

// DWORD
// WINAPI
// GetNamedSecurityInfoWNative(
	// LPWSTR pObjectName,
    // SE_OBJECT_TYPE ObjectType,
    // SECURITY_INFORMATION SecurityInfo,
    // PSID *ppsidOwner,
    // PSID *ppsidGroup,
    // PACL *ppDacl,
    // PACL *ppSacl,
    // PSECURITY_DESCRIPTOR *ppSecurityDescriptor
// );

/* ---------------------------
   Dynamic resolver (GetModuleHandleW + GetProcAddress)
   Insert this block after the Native prototypes in hooks.c
   Compatible C89 / WinXP
   --------------------------- */

static HMODULE ghAdvapi32 = NULL;

/* Function pointer declarations matching the real APIs */
static LSTATUS (WINAPI *pRegGetValueW)(
    HKEY, LPCWSTR, LPCWSTR, DWORD, LPDWORD, PVOID, LPDWORD
) = NULL;

static LSTATUS (WINAPI *pRegNotifyChangeKeyValue)(
    HKEY, BOOL, DWORD, HANDLE, BOOL
) = NULL;

static BOOL (WINAPI *pConvertStringSecurityDescriptorToSecurityDescriptorW)(
    LPCWSTR, DWORD, PSECURITY_DESCRIPTOR*, PULONG
) = NULL;

static DWORD (WINAPI *pSetNamedSecurityInfoW)(
    LPWSTR, SE_OBJECT_TYPE, SECURITY_INFORMATION,
    PSID, PSID, PACL, PACL
) = NULL;

static DWORD (WINAPI *pSetSecurityInfo)(
    HANDLE, SE_OBJECT_TYPE, SECURITY_INFORMATION,
    PSID, PSID, PACL, PACL
) = NULL;

static DWORD (WINAPI *pGetSecurityInfo)(
    HANDLE, SE_OBJECT_TYPE, SECURITY_INFORMATION,
    PSID*, PSID*, PACL*, PACL*, PSECURITY_DESCRIPTOR*
) = NULL;

static DWORD (WINAPI *pGetNamedSecurityInfoW)(
    LPWSTR, SE_OBJECT_TYPE, SECURITY_INFORMATION,
    PSID*, PSID*, PACL*, PACL*, PSECURITY_DESCRIPTOR*
) = NULL;

// /* Initialize pointers using GetModuleHandleW (no LoadLibrary) */
// BOOL InitNativeProcs(void)
// {
    // HMODULE h;
    // if (ghAdvapi32) return TRUE; /* já inicializado */

    // h = GetModuleHandleW(L"advapibase.dll");
    // if (!h) return FALSE;
    // ghAdvapi32 = h;

    // /* getprocaddress - use exact exported names */
    // pRegGetValueW = (void*) GetProcAddress(ghAdvapi32, "RegGetValueW");
    // pRegNotifyChangeKeyValue = (void*) GetProcAddress(ghAdvapi32, "RegNotifyChangeKeyValue");
    // pConvertStringSecurityDescriptorToSecurityDescriptorW = (void*) GetProcAddress(ghAdvapi32, "ConvertStringSecurityDescriptorToSecurityDescriptorW");
    // pSetNamedSecurityInfoW = (void*) GetProcAddress(ghAdvapi32, "SetNamedSecurityInfoW");
    // pSetSecurityInfo = (void*) GetProcAddress(ghAdvapi32, "SetSecurityInfo");
    // pGetSecurityInfo = (void*) GetProcAddress(ghAdvapi32, "GetSecurityInfo");
    // pGetNamedSecurityInfoW = (void*) GetProcAddress(ghAdvapi32, "GetNamedSecurityInfoW");

    // /* It's OK if some pointers are NULL (fallbacks in code may handle) */
    // return TRUE;
// }

/* ---------------------------
   Wrappers for Native functions
   These keep existing call-sites untouched.
   --------------------------- */

// LSTATUS 
// WINAPI 
// RegGetValueWNative(
    // HKEY hkey, 
    // LPCWSTR lpSubKey, 
    // LPCWSTR lpValue, 
    // DWORD dwFlags, 
    // LPDWORD pdwType, 
    // PVOID pvData, 
    // LPDWORD pcbData
// )
// {
    // if (!InitNativeProcs() || !pRegGetValueW) {
        // SetLastError(ERROR_PROC_NOT_FOUND);
        // return ERROR_PROC_NOT_FOUND; /* LSTATUS is LONG - returning an error code */
    // }
    // return pRegGetValueW(hkey, lpSubKey, lpValue, dwFlags, pdwType, pvData, pcbData);
// }

// LSTATUS 
// WINAPI 
// RegNotifyChangeKeyValueNative(
    // HKEY   hKey,
    // BOOL   bWatchSubtree,
    // DWORD  dwNotifyFilter,
    // HANDLE hEvent, 
    // BOOL   fAsynchronous
// )
// {
    // if (!InitNativeProcs() || !pRegNotifyChangeKeyValue) {
        // SetLastError(ERROR_PROC_NOT_FOUND);
        // return ERROR_PROC_NOT_FOUND;
    // }
    // return pRegNotifyChangeKeyValue(hKey, bWatchSubtree, dwNotifyFilter, hEvent, fAsynchronous);
// }

// BOOL 
// WINAPI
// DECLSPEC_HOTPATCH 
// ConvertStringSecurityDescriptorToSecurityDescriptorWNative(
        // const WCHAR *string, DWORD revision, PSECURITY_DESCRIPTOR *sd, ULONG *ret_size )
// {
    // if (!InitNativeProcs() || !pConvertStringSecurityDescriptorToSecurityDescriptorW) {
        // SetLastError(ERROR_PROC_NOT_FOUND);
        // return FALSE;
    // }
    // return pConvertStringSecurityDescriptorToSecurityDescriptorW(string, revision, sd, ret_size);
// }

// DWORD
// WINAPI
// SetNamedSecurityInfoWNative(
    // LPWSTR pObjectName,
    // SE_OBJECT_TYPE ObjectType,
    // SECURITY_INFORMATION SecurityInfo,
    // PSID psidOwner,
    // PSID psidGroup,
    // PACL pDacl,
    // PACL pSacl
// )
// {
    // if (!InitNativeProcs() || !pSetNamedSecurityInfoW) {
        // return ERROR_PROC_NOT_FOUND;
    // }
    // return pSetNamedSecurityInfoW(pObjectName, ObjectType, SecurityInfo, psidOwner, psidGroup, pDacl, pSacl);
// }

// DWORD
// WINAPI
// SetSecurityInfoNative(
    // HANDLE handle,
    // SE_OBJECT_TYPE ObjectType,
    // SECURITY_INFORMATION SecurityInfo,
    // PSID psidOwner,
    // PSID psidGroup,
    // PACL pDacl,
    // PACL pSacl
// )
// {
    // if (!InitNativeProcs() || !pSetSecurityInfo) {
        // return ERROR_PROC_NOT_FOUND;
    // }
    // return pSetSecurityInfo(handle, ObjectType, SecurityInfo, psidOwner, psidGroup, pDacl, pSacl);
// }

// DWORD
// WINAPI
// GetSecurityInfoNative(
    // HANDLE handle,
    // SE_OBJECT_TYPE ObjectType,
    // SECURITY_INFORMATION SecurityInfo,
    // PSID *ppsidOwner,
    // PSID *ppsidGroup,
    // PACL *ppDacl,
    // PACL *ppSacl,
    // PSECURITY_DESCRIPTOR *ppSecurityDescriptor
// )
// {
    // if (!InitNativeProcs() || !pGetSecurityInfo) {
        // return ERROR_PROC_NOT_FOUND;
    // }
    // return pGetSecurityInfo(handle, ObjectType, SecurityInfo, ppsidOwner, ppsidGroup, ppDacl, ppSacl, ppSecurityDescriptor);
// }

// DWORD
// WINAPI
// GetNamedSecurityInfoWNative(
    // LPWSTR pObjectName,
    // SE_OBJECT_TYPE ObjectType,
    // SECURITY_INFORMATION SecurityInfo,
    // PSID *ppsidOwner,
    // PSID *ppsidGroup,
    // PACL *ppDacl,
    // PACL *ppSacl,
    // PSECURITY_DESCRIPTOR *ppSecurityDescriptor
// )
// {
    // if (!InitNativeProcs() || !pGetNamedSecurityInfoW) {
        // return ERROR_PROC_NOT_FOUND;
    // }
    // return pGetNamedSecurityInfoW(pObjectName, ObjectType, SecurityInfo, ppsidOwner, ppsidGroup, ppDacl, ppSacl, ppSecurityDescriptor);
// }

// /* End of dynamic resolver block */

// LSTATUS 
// WINAPI 
// RegNotifyChangeKeyValueNative(
    // HKEY   hKey,
	// BOOL   bWatchSubtree,
	// DWORD  dwNotifyFilter,
	// HANDLE hEvent, 
	// BOOL   fAsynchronous
// );

// BOOL 
// WINAPI
// DECLSPEC_HOTPATCH 
// ConvertStringSecurityDescriptorToSecurityDescriptorWNative(
        // const WCHAR *string, DWORD revision, PSECURITY_DESCRIPTOR *sd, ULONG *ret_size );

static LPWSTR SERV_dup( LPCSTR str )
{
    UINT len;
    LPWSTR wstr;

    if( !str )
        return NULL;
    len = MultiByteToWideChar( CP_ACP, 0, str, -1, NULL, 0 );
    wstr = heap_alloc( len*sizeof (WCHAR) );
    MultiByteToWideChar( CP_ACP, 0, str, -1, wstr, len );
    return wstr;
}

static BOOL
BuildDefaultMandatoryLabelSacl(
    PACL SaclBuf,
    DWORD SaclBufSize)
{
    static const SID MediumSid = {
        SID_REVISION, 1, { SECURITY_MANDATORY_LABEL_AUTHORITY },
        { SECURITY_MANDATORY_MEDIUM_RID }
    };

    if (!NT_SUCCESS(RtlCreateAcl(SaclBuf, SaclBufSize, ACL_REVISION)))
        return FALSE;

    if (!NT_SUCCESS(RtlAddMandatoryAce(SaclBuf,
                                       ACL_REVISION,
                                       0,
                                       SYSTEM_MANDATORY_LABEL_NO_WRITE_UP,
                                       SYSTEM_MANDATORY_LABEL_ACE_TYPE,
                                       (PSID)&MediumSid)))
    {
        return FALSE;
    }

    return TRUE;
}

static BOOL
BuildSelfRelativeSdWithLabel(
    PSECURITY_DESCRIPTOR BaseSd OPTIONAL,
    PSECURITY_DESCRIPTOR OutSd OPTIONAL,
    PDWORD OutSize)
{
    BYTE SaclBuf[sizeof(ACL) + sizeof(SYSTEM_MANDATORY_LABEL_ACE) + SECURITY_MAX_SID_SIZE];
    SECURITY_DESCRIPTOR AbsSd;
    PSID Owner = NULL, Group = NULL;
    PACL Dacl = NULL;
    BOOL OwnerDef = FALSE, GroupDef = FALSE, DaclPresent = FALSE, DaclDef = FALSE;
    DWORD Needed = 0;

    if (!BuildDefaultMandatoryLabelSacl((PACL)SaclBuf, sizeof(SaclBuf)))
    {
        SetLastError(ERROR_INTERNAL_ERROR);
        return FALSE;
    }

    if (!InitializeSecurityDescriptor(&AbsSd, SECURITY_DESCRIPTOR_REVISION))
        return FALSE;

    if (BaseSd)
    {
        if (GetSecurityDescriptorOwner(BaseSd, &Owner, &OwnerDef) && Owner)
            SetSecurityDescriptorOwner(&AbsSd, Owner, OwnerDef);
        if (GetSecurityDescriptorGroup(BaseSd, &Group, &GroupDef) && Group)
            SetSecurityDescriptorGroup(&AbsSd, Group, GroupDef);
        if (GetSecurityDescriptorDacl(BaseSd, &DaclPresent, &Dacl, &DaclDef) && DaclPresent)
            SetSecurityDescriptorDacl(&AbsSd, TRUE, Dacl, DaclDef);
    }

    if (!SetSecurityDescriptorSacl(&AbsSd, TRUE, (PACL)SaclBuf, FALSE))
        return FALSE;

    Needed = OutSize ? *OutSize : 0;
    if (!MakeSelfRelativeSD(&AbsSd, OutSd, &Needed))
    {
        if (OutSize)
            *OutSize = Needed;
        return FALSE;
    }

    if (OutSize)
        *OutSize = Needed;
    return TRUE;
}

static DWORD
AllocMergedLabelSd(
    PSECURITY_DESCRIPTOR BaseSd OPTIONAL,
    PSID *ppsidOwner,
    PSID *ppsidGroup,
    PACL *ppDacl,
    PACL *ppSacl,
    PSECURITY_DESCRIPTOR *ppSecurityDescriptor)
{
    DWORD Needed = 0;
    PSECURITY_DESCRIPTOR NewSd;
    BOOL Dummy = FALSE, Present = FALSE;
    PSID Owner = NULL, Group = NULL;
    PACL Dacl = NULL, Sacl = NULL;

    BuildSelfRelativeSdWithLabel(BaseSd, NULL, &Needed);
    if (Needed == 0)
        return ERROR_INTERNAL_ERROR;

    NewSd = LocalAlloc(LPTR, Needed);
    if (!NewSd)
        return ERROR_NOT_ENOUGH_MEMORY;

    if (!BuildSelfRelativeSdWithLabel(BaseSd, NewSd, &Needed))
    {
        DWORD Err = GetLastError();
        LocalFree(NewSd);
        return Err ? Err : ERROR_INTERNAL_ERROR;
    }

    if (ppsidOwner)
    {
        GetSecurityDescriptorOwner(NewSd, &Owner, &Dummy);
        *ppsidOwner = Owner;
    }
    if (ppsidGroup)
    {
        GetSecurityDescriptorGroup(NewSd, &Group, &Dummy);
        *ppsidGroup = Group;
    }
    if (ppDacl)
    {
        GetSecurityDescriptorDacl(NewSd, &Present, &Dacl, &Dummy);
        *ppDacl = Present ? Dacl : NULL;
    }
    if (ppSacl)
    {
        GetSecurityDescriptorSacl(NewSd, &Present, &Sacl, &Dummy);
        *ppSacl = Present ? Sacl : NULL;
    }
    if (ppSecurityDescriptor)
        *ppSecurityDescriptor = NewSd;
    else
        LocalFree(NewSd);

    return ERROR_SUCCESS;
}

#ifndef EXTENDED_STARTUPINFO_PRESENT
#define EXTENDED_STARTUPINFO_PRESENT 0x00080000
#endif
#define OCA_PROC_THREAD_ATTRIBUTE_JOB_LIST 0x0002000D

typedef struct _OCA_STARTUPINFOEXW
{
    STARTUPINFOW StartupInfo;
    PVOID lpAttributeList;
} OCA_STARTUPINFOEXW;

typedef struct _OCA_PROC_THREAD_ATTRIBUTE
{
    DWORD_PTR Attribute;
    SIZE_T cbSize;
    PVOID lpValue;
} OCA_PROC_THREAD_ATTRIBUTE;

typedef struct _OCA_PROC_THREAD_ATTRIBUTE_LIST
{
    DWORD AttributeFlags;
    DWORD MaxCount;
    DWORD Count;
    DWORD Pad4B;
    OCA_PROC_THREAD_ATTRIBUTE *ExtendedEntry;
    OCA_PROC_THREAD_ATTRIBUTE AttributeList[1];
} OCA_PROC_THREAD_ATTRIBUTE_LIST;

BOOL
WINAPI
CreateProcessAsUserWInternal(
    HANDLE hToken,
    LPCWSTR lpApplicationName,
    LPWSTR lpCommandLine,
    LPSECURITY_ATTRIBUTES lpProcessAttributes,
    LPSECURITY_ATTRIBUTES lpThreadAttributes,
    BOOL bInheritHandles,
    DWORD dwCreationFlags,
    LPVOID lpEnvironment,
    LPCWSTR lpCurrentDirectory,
    LPSTARTUPINFOW lpStartupInfo,
    LPPROCESS_INFORMATION lpProcessInformation)
{
    OCA_PROC_THREAD_ATTRIBUTE_LIST *AttrList = NULL;
    OCA_PROC_THREAD_ATTRIBUTE SavedJobAttr;
    ULONG SavedIndex = (ULONG)-1;
    DWORD SavedFlags = 0;
    PHANDLE JobHandles = NULL;
    SIZE_T JobCount = 0;
    DWORD EffectiveFlags = dwCreationFlags;
    BOOL AddedSuspended = FALSE;
    BOOL Res;
    DWORD LastErr = 0;

    if ((dwCreationFlags & EXTENDED_STARTUPINFO_PRESENT) &&
        lpStartupInfo != NULL &&
        lpStartupInfo->cb >= sizeof(OCA_STARTUPINFOEXW))
    {
        OCA_STARTUPINFOEXW *SiEx = (OCA_STARTUPINFOEXW *)lpStartupInfo;
        AttrList = (OCA_PROC_THREAD_ATTRIBUTE_LIST *)SiEx->lpAttributeList;
        if (AttrList != NULL && AttrList->Count <= AttrList->MaxCount)
        {
            ULONG i;
            for (i = 0; i < AttrList->Count; i++)
            {
                if (AttrList->AttributeList[i].Attribute == OCA_PROC_THREAD_ATTRIBUTE_JOB_LIST &&
                    AttrList->AttributeList[i].lpValue != NULL &&
                    AttrList->AttributeList[i].cbSize >= sizeof(HANDLE))
                {
                    SavedIndex = i;
                    SavedJobAttr = AttrList->AttributeList[i];
                    SavedFlags = AttrList->AttributeFlags;
                    JobHandles = (PHANDLE)SavedJobAttr.lpValue;
                    JobCount = SavedJobAttr.cbSize / sizeof(HANDLE);
                    if (i + 1 < AttrList->Count)
                    {
                        memmove(&AttrList->AttributeList[i],
                                &AttrList->AttributeList[i + 1],
                                (AttrList->Count - i - 1) * sizeof(OCA_PROC_THREAD_ATTRIBUTE));
                    }
                    AttrList->Count--;
                    AttrList->AttributeFlags &= ~(1u << 13);
                    if (!(dwCreationFlags & CREATE_SUSPENDED))
                    {
                        EffectiveFlags |= CREATE_SUSPENDED;
                        AddedSuspended = TRUE;
                    }
                    break;
                }
            }
        }
    }

    Res = CreateProcessAsUserW(hToken,
                               lpApplicationName,
                               lpCommandLine,
                               lpProcessAttributes,
                               lpThreadAttributes,
                               bInheritHandles,
                               EffectiveFlags,
                               lpEnvironment,
                               lpCurrentDirectory,
                               lpStartupInfo,
                               lpProcessInformation);
    LastErr = GetLastError();

    if (SavedIndex != (ULONG)-1 && AttrList != NULL)
    {
        if (SavedIndex < AttrList->Count)
        {
            memmove(&AttrList->AttributeList[SavedIndex + 1],
                    &AttrList->AttributeList[SavedIndex],
                    (AttrList->Count - SavedIndex) * sizeof(OCA_PROC_THREAD_ATTRIBUTE));
        }
        AttrList->AttributeList[SavedIndex] = SavedJobAttr;
        AttrList->Count++;
        AttrList->AttributeFlags = SavedFlags;
    }

    if (Res && JobCount > 0 && lpProcessInformation && lpProcessInformation->hProcess)
    {
        SIZE_T j;
        for (j = 0; j < JobCount; j++)
        {
            if (JobHandles[j] != NULL)
                AssignProcessToJobObject(JobHandles[j], lpProcessInformation->hProcess);
        }
        if (AddedSuspended && lpProcessInformation->hThread)
            ResumeThread(lpProcessInformation->hThread);
    }

    SetLastError(LastErr);
    return Res;
}

BOOL
WINAPI
DuplicateTokenExInternal(
    HANDLE hExistingToken,
    DWORD dwDesiredAccess,
    LPSECURITY_ATTRIBUTES lpTokenAttributes,
    SECURITY_IMPERSONATION_LEVEL ImpersonationLevel,
    TOKEN_TYPE TokenType,
    PHANDLE phNewToken)
{
    BOOL Res;

    Res = DuplicateTokenEx(hExistingToken,
                           dwDesiredAccess,
                           lpTokenAttributes,
                           ImpersonationLevel,
                           TokenType,
                           phNewToken);
    if (Res && phNewToken && *phNewToken)
    {
        BYTE LabelBuf[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE];
        ULONG RetLen = 0;

        if (NT_SUCCESS(NtQueryInformationToken(hExistingToken,
                                               TokenIntegrityLevel,
                                               LabelBuf,
                                               sizeof(LabelBuf),
                                               &RetLen)))
        {
            NtSetInformationToken(*phNewToken,
                                  TokenIntegrityLevel,
                                  LabelBuf,
                                  RetLen);
        }
    }

    return Res;
}

BOOL
APIENTRY
GetTokenInformationInternal (
    HANDLE TokenHandle,
    TOKEN_INFORMATION_CLASS TokenInformationClass,
    PVOID TokenInformation,
    DWORD TokenInformationLength,
    PDWORD ReturnLength
    )
{
    NTSTATUS Status;

    Status = NtQueryInformationToken(TokenHandle,
                                     TokenInformationClass,
                                     TokenInformation,
                                     TokenInformationLength,
                                     (PULONG)ReturnLength);
    if (!NT_SUCCESS(Status))
    {
        SetLastError(RtlNtStatusToDosError(Status));
        return FALSE;
    }

    return TRUE;
}

BOOL
APIENTRY
SetTokenInformationInternal (
    HANDLE TokenHandle,
    TOKEN_INFORMATION_CLASS TokenInformationClass,
    PVOID TokenInformation,
    DWORD TokenInformationLength
    )
{
    NTSTATUS Status;

    Status = NtSetInformationToken(TokenHandle,
                                   TokenInformationClass,
                                   TokenInformation,
                                   TokenInformationLength);
    if (!NT_SUCCESS(Status))
    {
        SetLastError(RtlNtStatusToDosError(Status));
        return FALSE;
    }

    return TRUE;
}

BOOL
WINAPI
GetKernelObjectSecurityInternal(
  _In_      HANDLE               Handle,
  _In_      SECURITY_INFORMATION RequestedInformation,
  _Out_opt_ PSECURITY_DESCRIPTOR pSecurityDescriptor,
  _In_      DWORD                nLength,
  _Out_     LPDWORD              lpnLengthNeeded
)
{
    SECURITY_INFORMATION BaseInfo;
    NTSTATUS Status;
    DWORD Needed;

    if (!(RequestedInformation & LABEL_SECURITY_INFORMATION))
    {
        return set_ntstatus(NtQuerySecurityObject(Handle,
                                                  RequestedInformation,
                                                  pSecurityDescriptor,
                                                  nLength,
                                                  lpnLengthNeeded));
    }

    if (!lpnLengthNeeded)
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    BaseInfo = RequestedInformation & ~LABEL_SECURITY_INFORMATION;
    if (BaseInfo == 0)
    {
        Needed = nLength;
        if (!BuildSelfRelativeSdWithLabel(NULL, pSecurityDescriptor, &Needed))
        {
            *lpnLengthNeeded = Needed;
            if (GetLastError() == ERROR_INSUFFICIENT_BUFFER)
                return FALSE;
            return FALSE;
        }
        *lpnLengthNeeded = Needed;
        return TRUE;
    }

    if (BaseInfo & SACL_SECURITY_INFORMATION)
    {
        return set_ntstatus(NtQuerySecurityObject(Handle,
                                                  BaseInfo,
                                                  pSecurityDescriptor,
                                                  nLength,
                                                  lpnLengthNeeded));
    }

    {
        ULONG BaseLen = 0;
        PSECURITY_DESCRIPTOR BaseSd = NULL;

        Status = NtQuerySecurityObject(Handle, BaseInfo, NULL, 0, &BaseLen);
        if (Status != STATUS_BUFFER_TOO_SMALL && !NT_SUCCESS(Status))
            return set_ntstatus(Status);

        if (BaseLen > 0)
        {
            BaseSd = RtlAllocateHeap(RtlGetProcessHeap(), 0, BaseLen);
            if (!BaseSd)
            {
                SetLastError(ERROR_NOT_ENOUGH_MEMORY);
                return FALSE;
            }

            Status = NtQuerySecurityObject(Handle, BaseInfo, BaseSd, BaseLen, &BaseLen);
            if (!NT_SUCCESS(Status))
            {
                RtlFreeHeap(RtlGetProcessHeap(), 0, BaseSd);
                return set_ntstatus(Status);
            }
        }

        Needed = nLength;
        if (!BuildSelfRelativeSdWithLabel(BaseSd, pSecurityDescriptor, &Needed))
        {
            DWORD Err = GetLastError();
            if (BaseSd)
                RtlFreeHeap(RtlGetProcessHeap(), 0, BaseSd);
            *lpnLengthNeeded = Needed;
            SetLastError(Err);
            return FALSE;
        }

        if (BaseSd)
            RtlFreeHeap(RtlGetProcessHeap(), 0, BaseSd);
        *lpnLengthNeeded = Needed;
        return TRUE;
    }
}

BOOL
WINAPI
SetKernelObjectSecurityInternal(
  _In_ HANDLE               Handle,
  _In_ SECURITY_INFORMATION SecurityInformation,
  _In_ PSECURITY_DESCRIPTOR SecurityDescriptor
)
{
    NTSTATUS Status;
    SECURITY_INFORMATION BaseInfo;

    if (SecurityInformation & LABEL_SECURITY_INFORMATION)
    {
        if (!SecurityDescriptor || !IsValidSecurityDescriptor(SecurityDescriptor))
        {
            SetLastError(ERROR_INVALID_SECURITY_DESCR);
            return FALSE;
        }

        BaseInfo = SecurityInformation & ~LABEL_SECURITY_INFORMATION;
        if (BaseInfo == 0)
            return TRUE;

        SecurityInformation = BaseInfo;
    }

    Status = NtSetSecurityObject(Handle,
                                 SecurityInformation,
                                 SecurityDescriptor);
    if (!NT_SUCCESS(Status))
    {
        SetLastError(RtlNtStatusToDosError(Status));
        return FALSE;
    }

    return TRUE;
}

/**********************************************************************
 * SetNamedSecurityInfoW			EXPORTED
 *
 * @implemented
 */
DWORD
WINAPI
SetNamedSecurityInfoWInternal(
	LPWSTR pObjectName,
    SE_OBJECT_TYPE ObjectType,
    SECURITY_INFORMATION SecurityInfo,
    PSID psidOwner,
    PSID psidGroup,
    PACL pDacl,
    PACL pSacl)
{
    if (SecurityInfo & LABEL_SECURITY_INFORMATION)
    {
        SecurityInfo &= ~LABEL_SECURITY_INFORMATION;
        if (SecurityInfo == 0)
            return ERROR_SUCCESS;
        if (!(SecurityInfo & SACL_SECURITY_INFORMATION))
            pSacl = NULL;
    }

    return SetNamedSecurityInfoW(pObjectName,
                                 ObjectType,
                                 SecurityInfo,
                                 psidOwner,
                                 psidGroup,
                                 pDacl,
                                 pSacl);
}

/**********************************************************************
 * SetSecurityInfo			EXPORTED
 *
 * @implemented
 */
DWORD
WINAPI
SetSecurityInfoInternal(
	HANDLE handle,
    SE_OBJECT_TYPE ObjectType,
    SECURITY_INFORMATION SecurityInfo,
    PSID psidOwner,
    PSID psidGroup,
    PACL pDacl,
    PACL pSacl)
{
    if (SecurityInfo & LABEL_SECURITY_INFORMATION)
    {
        SecurityInfo &= ~LABEL_SECURITY_INFORMATION;
        if (SecurityInfo == 0)
            return ERROR_SUCCESS;
        if (!(SecurityInfo & SACL_SECURITY_INFORMATION))
            pSacl = NULL;
    }

    return SetSecurityInfo(handle,
                           ObjectType,
                           SecurityInfo,
                           psidOwner,
                           psidGroup,
                           pDacl,
                           pSacl);
}

DWORD
WINAPI
GetSecurityInfoInternal(
	HANDLE handle,
    SE_OBJECT_TYPE ObjectType,
    SECURITY_INFORMATION SecurityInfo,
    PSID *ppsidOwner,
    PSID *ppsidGroup,
    PACL *ppDacl,
    PACL *ppSacl,
    PSECURITY_DESCRIPTOR *ppSecurityDescriptor
)
{
    SECURITY_INFORMATION BaseInfo;
    PSECURITY_DESCRIPTOR BaseSd = NULL;
    DWORD Resp;

    if (!(SecurityInfo & LABEL_SECURITY_INFORMATION))
    {
        return GetSecurityInfo(handle,
                               ObjectType,
                               SecurityInfo,
                               ppsidOwner,
                               ppsidGroup,
                               ppDacl,
                               ppSacl,
                               ppSecurityDescriptor);
    }

    BaseInfo = SecurityInfo & ~LABEL_SECURITY_INFORMATION;
    if (BaseInfo == 0)
    {
        return AllocMergedLabelSd(NULL,
                                  ppsidOwner,
                                  ppsidGroup,
                                  ppDacl,
                                  ppSacl,
                                  ppSecurityDescriptor);
    }

    if (BaseInfo & SACL_SECURITY_INFORMATION)
    {
        return GetSecurityInfo(handle,
                               ObjectType,
                               BaseInfo,
                               ppsidOwner,
                               ppsidGroup,
                               ppDacl,
                               ppSacl,
                               ppSecurityDescriptor);
    }

    Resp = GetSecurityInfo(handle,
                           ObjectType,
                           BaseInfo,
                           NULL,
                           NULL,
                           NULL,
                           NULL,
                           &BaseSd);
    if (Resp != ERROR_SUCCESS)
        return Resp;

    Resp = AllocMergedLabelSd(BaseSd,
                              ppsidOwner,
                              ppsidGroup,
                              ppDacl,
                              ppSacl,
                              ppSecurityDescriptor);
    if (BaseSd)
        LocalFree(BaseSd);
    return Resp;
}

/**********************************************************************
 * GetNamedSecurityInfoW			EXPORTED
 *
 * @implemented
 */
DWORD
WINAPI
GetNamedSecurityInfoWInternal(
	LPWSTR pObjectName,
    SE_OBJECT_TYPE ObjectType,
    SECURITY_INFORMATION SecurityInfo,
    PSID *ppsidOwner,
    PSID *ppsidGroup,
    PACL *ppDacl,
    PACL *ppSacl,
    PSECURITY_DESCRIPTOR *ppSecurityDescriptor
)
{
    SECURITY_INFORMATION BaseInfo;
    PSECURITY_DESCRIPTOR BaseSd = NULL;
    DWORD Resp;

    if (!(SecurityInfo & LABEL_SECURITY_INFORMATION))
    {
        return GetNamedSecurityInfoW(pObjectName,
                                     ObjectType,
                                     SecurityInfo,
                                     ppsidOwner,
                                     ppsidGroup,
                                     ppDacl,
                                     ppSacl,
                                     ppSecurityDescriptor);
    }

    BaseInfo = SecurityInfo & ~LABEL_SECURITY_INFORMATION;
    if (BaseInfo == 0)
    {
        return AllocMergedLabelSd(NULL,
                                  ppsidOwner,
                                  ppsidGroup,
                                  ppDacl,
                                  ppSacl,
                                  ppSecurityDescriptor);
    }

    if (BaseInfo & SACL_SECURITY_INFORMATION)
    {
        return GetNamedSecurityInfoW(pObjectName,
                                     ObjectType,
                                     BaseInfo,
                                     ppsidOwner,
                                     ppsidGroup,
                                     ppDacl,
                                     ppSacl,
                                     ppSecurityDescriptor);
    }

    Resp = GetNamedSecurityInfoW(pObjectName,
                                 ObjectType,
                                 BaseInfo,
                                 NULL,
                                 NULL,
                                 NULL,
                                 NULL,
                                 &BaseSd);
    if (Resp != ERROR_SUCCESS)
        return Resp;

    Resp = AllocMergedLabelSd(BaseSd,
                              ppsidOwner,
                              ppsidGroup,
                              ppDacl,
                              ppSacl,
                              ppSecurityDescriptor);
    if (BaseSd)
        LocalFree(BaseSd);
    return Resp;
}

/******************************************************************************
 *     ConvertStringSecurityDescriptorToSecurityDescriptorW   (sechost.@)
 */
BOOL 
WINAPI
DECLSPEC_HOTPATCH 
ConvertStringSecurityDescriptorToSecurityDescriptorWInternal(
        const WCHAR *string, DWORD revision, PSECURITY_DESCRIPTOR *sd, ULONG *ret_size )
{
    return ConvertStringSecurityDescriptorToSecurityDescriptorWImpl(string, revision, sd, ret_size);
}

/******************************************************************************
 * ConvertStringSecurityDescriptorToSecurityDescriptorA [ADVAPI32.@]
 */
BOOL 
WINAPI 
ConvertStringSecurityDescriptorToSecurityDescriptorAInternal(
        LPCSTR StringSecurityDescriptor,
        DWORD StringSDRevision,
        PSECURITY_DESCRIPTOR* SecurityDescriptor,
        PULONG SecurityDescriptorSize)
{
    BOOL ret;
    LPWSTR StringSecurityDescriptorW;

    TRACE("%s, %u, %p, %p\n", debugstr_a(StringSecurityDescriptor), StringSDRevision,
          SecurityDescriptor, SecurityDescriptorSize);

    if(!StringSecurityDescriptor)
        return FALSE;

    StringSecurityDescriptorW = strdupAW(StringSecurityDescriptor);
    ret = ConvertStringSecurityDescriptorToSecurityDescriptorWInternal(StringSecurityDescriptorW,
                                                               StringSDRevision, SecurityDescriptor,
                                                               SecurityDescriptorSize);
    heap_free(StringSecurityDescriptorW);

    return ret;
}	

/******************************************************************************
 *     ConvertStringSidToSidW   (sechost.@)
 */
BOOL 
WINAPI 
DECLSPEC_HOTPATCH 
ConvertStringSidToSidWInternal( const WCHAR *string, PSID *sid )
{
    return ConvertStringSidToSidWImpl(string, sid);
}

/******************************************************************************
 * ConvertStringSidToSidA [ADVAPI32.@]
 */
BOOL WINAPI ConvertStringSidToSidAInternal(LPCSTR StringSid, PSID* Sid)
{
    BOOL bret = FALSE;

    TRACE("%s, %p\n", debugstr_a(StringSid), Sid);
    if (GetVersion() & 0x80000000)
        SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
    else if (!StringSid || !Sid)
        SetLastError(ERROR_INVALID_PARAMETER);
    else
    {
        WCHAR *wStringSid = SERV_dup(StringSid);
        bret = ConvertStringSidToSidWInternal(wStringSid, Sid);
        heap_free(wStringSid);
    }
    return bret;
}

/******************************************************************************
 * CreateWellKnownSid   (kernelex.@)
 */
BOOL WINAPI CreateWellKnownSidInternal( WELL_KNOWN_SID_TYPE type, PSID domain, PSID sid, DWORD *size )
{
    return CreateWellKnownSidImpl(type, domain, sid, size);
}

/******************************************************************************
 * IsWellKnownSid   (kernelex.@)
 */
BOOL WINAPI IsWellKnownSidInternal( PSID sid, WELL_KNOWN_SID_TYPE type )
{
    return IsWellKnownSidImpl(sid, type);
}

// Prior to Windows 8.1, RegGetValueW does not support using REG_EXPAND_SZ without also using REG_NOEXPAND.
// While it's a minor thing, the launcher for Python 3.11 and above will fail to detect any Python installations.
// Work around this bug.
LSTATUS 
WINAPI 
RegGetValueWInternal(
    HKEY hkey, 
    LPCWSTR lpSubKey, 
    LPCWSTR lpValue, 
    DWORD dwFlags, 
    LPDWORD pdwType, 
    PVOID pvData, 
    LPDWORD pcbData
) 
{
    // First, check if the flags conflict. This is completely unsupported prior to Windows 8.1. While it's possible
    // to remove the check, it WILL result in issues.
    if ((dwFlags & RRF_RT_REG_EXPAND_SZ) && !(dwFlags & RRF_NOEXPAND)) {
        // Call RegGetValueW from PythonWin7, which is confirmed to fix this exact sceneraio.
        return Py_RegGetValueW(hkey, lpSubKey, lpValue, dwFlags, pdwType, pvData, pcbData);
    }
	
	// InitNativeProcs();
	
	// //Check if original advapi32 has RegGetValueW, then, return original
    // if (pRegGetValueW){
		// return pRegGetValueW(hkey, lpSubKey, lpValue, dwFlags, pdwType, pvData, pcbData);
	// }
	
    // Otherwise, call RegGetValueW like normal.	
    return RegGetValueW(hkey, lpSubKey, lpValue, dwFlags, pdwType, pvData, pcbData);
}

LSTATUS 
WINAPI 
RegNotifyChangeKeyValueInternal(
    HKEY   hKey,
	BOOL   bWatchSubtree,
	DWORD  dwNotifyFilter,
	HANDLE hEvent, 
	BOOL   fAsynchronous
) 
{
	//For fix Dns Error on Electron
    return RegNotifyChangeKeyValue(hKey, bWatchSubtree, dwNotifyFilter & ~REG_NOTIFY_THREAD_AGNOSTIC, hEvent, fAsynchronous);
}

BOOLEAN
IsHklmWindowsNT(HANDLE hKey)
{
    BYTE buffer[1024];
    ULONG ret;
    NTSTATUS st;
    PKEY_NAME_INFORMATION info;
    ULONG chars;
    static const WCHAR TargetPrefix[] =
        L"\\Registry\\Machine\\Software\\Microsoft\\Windows NT";
    ULONG prefixLen;

    st = NtQueryKey(hKey,
                    KeyNameInformation,
                    buffer,
                    sizeof(buffer),
                    &ret);

    if (!NT_SUCCESS(st))
        return FALSE;

    info = (PKEY_NAME_INFORMATION)buffer;

    chars = info->NameLength / sizeof(WCHAR);
    prefixLen = (ULONG)wcslen(TargetPrefix);

    if (chars < prefixLen)
        return FALSE;

    if (_wcsnicmp(info->Name, TargetPrefix, prefixLen) == 0)
        return TRUE;

    return FALSE;
}

/* Assume que os prototypes e imports necess?rios existem:
   NtQueryValueKey, NtQueryKey, RtlNtStatusToDosError, MapDefaultKey, ClosePredefKey,
   IsHKCRKey, QueryHKCRValue, ReadEmulatedVersion, GetProcessHeap, HeapAlloc, HeapFree,
   KEY_VALUE_PARTIAL_INFORMATION, KEY_NAME_INFORMATION, etc.
*/

#define EMULATED_BUF_CHARS 64
#define LOCAL_QUERY_BUFFER 256
#define INFO_BASE offsetof(KEY_VALUE_PARTIAL_INFORMATION, Data)

LSTATUS WINAPI RegQueryValueExWInternal(
    HKEY hKey,
    LPCWSTR lpValueName,
    LPDWORD lpReserved,
    LPDWORD lpType,
    LPBYTE lpData,
    LPDWORD lpcbData
)
{
    PPEB Peb;
    WCHAR versionBuf[32];
    SIZE_T need;
    DWORD cb;

    UNREFERENCED_PARAMETER(lpReserved);

    Peb = NtCurrentPeb();

    /* S� intercepta HKLM\Software\Microsoft\Windows NT\CurrentVersion */
    if (!IsHklmWindowsNT(hKey))
        return RegQueryValueExW(
            hKey, lpValueName, lpReserved, lpType, lpData, lpcbData
        );

    /*  intercepta CurrentVersion */
    if (!lpValueName || _wcsicmp(lpValueName, L"CurrentVersion") != 0)
        return RegQueryValueExW(
            hKey, lpValueName, lpReserved, lpType, lpData, lpcbData
        );

    /*
     * Compoe string diretamente do PEB
     * Ex: "6.1", "10.0"
     */
    swprintf(
        versionBuf,
        L"%lu.%lu",
        Peb->OSMajorVersion,
        Peb->OSMinorVersion
    );

    cb = (DWORD)(lstrlenW(versionBuf) + 1);
    need = cb * sizeof(WCHAR);

    if (lpType)
        *lpType = REG_SZ;

    if (lpcbData)
    {
        if (!lpData)
        {
            /* Apenas informa o tamanho necessário */
            *lpcbData = (DWORD)need;
            return ERROR_SUCCESS;
        }

        if (*lpcbData < need)
        {
            *lpcbData = (DWORD)need;
            return ERROR_MORE_DATA;
        }

        memcpy(lpData, versionBuf, need);
        *lpcbData = (DWORD)need;
    }

    return ERROR_SUCCESS;
}


LSTATUS WINAPI RegQueryValueExAInternal(
    HKEY hKey,
    LPCSTR lpValueName,
    LPDWORD lpReserved,
    LPDWORD lpType,
    LPBYTE lpData,
    LPDWORD lpcbData
)
{
    PPEB  Peb;
    CHAR  versionBuf[32];
    SIZE_T need;
    DWORD cb;

    UNREFERENCED_PARAMETER(lpReserved);

    Peb = NtCurrentPeb();

    /* Só intercepta HKLM\Software\Microsoft\Windows NT\CurrentVersion */
    if (!IsHklmWindowsNT(hKey))
        return RegQueryValueExA(
            hKey, lpValueName, lpReserved, lpType, lpData, lpcbData
        );

    /* Só intercepta CurrentVersion */
    if (!lpValueName || _stricmp(lpValueName, "CurrentVersion") != 0)
        return RegQueryValueExA(
            hKey, lpValueName, lpReserved, lpType, lpData, lpcbData
        );

    /*
     * Ex: "6.1", "10.0"
     */
    sprintf(
        versionBuf,
        "%lu.%lu",
        Peb->OSMajorVersion,
        Peb->OSMinorVersion
    );

    cb   = (DWORD)(lstrlenA(versionBuf) + 1);
    need = cb * sizeof(CHAR);

    if (lpType)
        *lpType = REG_SZ;

    if (lpcbData)
    {
        if (!lpData)
        {
            *lpcbData = (DWORD)need;
            return ERROR_SUCCESS;
        }

        if (*lpcbData < need)
        {
            *lpcbData = (DWORD)need;
            return ERROR_MORE_DATA;
        }

        memcpy(lpData, versionBuf, need);
        *lpcbData = (DWORD)need;
    }

    return ERROR_SUCCESS;
}

LSTATUS WINAPI RegQueryValueWInternal(
    HKEY hKey,
    LPCWSTR lpSubKey,
    LPWSTR lpData,
    PLONG lpcbData
)
{
    PPEB  Peb;
    WCHAR versionBuf[32];
    LONG  need;

    Peb = NtCurrentPeb();

    if (!IsHklmWindowsNT(hKey))
        return RegQueryValueW(hKey, lpSubKey, lpData, lpcbData);

    if (!lpSubKey || _wcsicmp(lpSubKey, L"CurrentVersion") != 0)
        return RegQueryValueW(hKey, lpSubKey, lpData, lpcbData);

    swprintf(
        versionBuf,
        L"%lu.%lu",
        Peb->OSMajorVersion,
        Peb->OSMinorVersion
    );

    need = (LONG)((lstrlenW(versionBuf) + 1) * sizeof(WCHAR));

    if (!lpcbData)
        return ERROR_SUCCESS;

    if (!lpData)
    {
        *lpcbData = need;
        return ERROR_SUCCESS;
    }

    if (*lpcbData < need)
    {
        *lpcbData = need;
        return ERROR_MORE_DATA;
    }

    memcpy(lpData, versionBuf, need);
    *lpcbData = need;

    return ERROR_SUCCESS;
}

LSTATUS WINAPI RegQueryValueAInternal(
    HKEY hKey,
    LPCSTR lpSubKey,
    LPSTR lpData,
    PLONG lpcbData
)
{
    PPEB  Peb;
    CHAR  versionBuf[32];
    LONG  need;

    Peb = NtCurrentPeb();

    if (!IsHklmWindowsNT(hKey))
        return RegQueryValueA(hKey, lpSubKey, lpData, lpcbData);

    if (!lpSubKey || _stricmp(lpSubKey, "CurrentVersion") != 0)
        return RegQueryValueA(hKey, lpSubKey, lpData, lpcbData);

    sprintf(
        versionBuf,
        "%lu.%lu",
        Peb->OSMajorVersion,
        Peb->OSMinorVersion
    );

    need = (LONG)(lstrlenA(versionBuf) + 1);

    if (!lpcbData)
        return ERROR_SUCCESS;

    if (!lpData)
    {
        *lpcbData = need;
        return ERROR_SUCCESS;
    }

    if (*lpcbData < need)
    {
        *lpcbData = need;
        return ERROR_MORE_DATA;
    }

    memcpy(lpData, versionBuf, need);
    *lpcbData = need;

    return ERROR_SUCCESS;
}