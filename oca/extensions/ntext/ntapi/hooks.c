/*++

Copyright (c) 2018 Shorthorn Project

Module Name:

    hooks.c

Abstract:

    Implement Hooks of Nt functions

Author:

    Skulltrail 18-March-2018

Revision History:

--*/

#include "main.h"

static UNICODE_STRING NtDllName = RTL_CONSTANT_STRING(L"ntdll.dll");

static ANSI_STRING NtGetpCurrentProcessorNumberProcName = RTL_CONSTANT_STRING("NtGetCurrentProcessorNumber");

ULONG NTAPI RtlpGetCurrentProcessorNumber();

ULONG (NTAPI *NtGetpCurrentProcessorNumber)(IN VOID);

static ULONG execute_flags = MEM_EXECUTE_OPTION_DISABLE;

ULONG_PTR get_system_affinity_mask(void)
{
    ULONG num_cpus = NtCurrentTeb()->ProcessEnvironmentBlock->NumberOfProcessors;
    if (num_cpus >= sizeof(ULONG_PTR) * 8) return ~(ULONG_PTR)0;
    return ((ULONG_PTR)1 << num_cpus) - 1;
}

NTSTATUS
NTAPI
NtQuerySectionInternal(
  IN HANDLE               SectionHandle,
  IN SECTION_INFORMATION_CLASS InformationClass,
  OUT PVOID               InformationBuffer,
  IN SIZE_T               InformationBufferSize,
  OUT PSIZE_T             ResultLength OPTIONAL 
)
{
    NTSTATUS Status;
    PSECTION_IMAGE_INFORMATION Sii;
    
    //Implement hook for bypass major version verification on CreateProcessInternal
    Status = NtQuerySection(SectionHandle, InformationClass, InformationBuffer, InformationBufferSize, ResultLength);
    if(NT_SUCCESS(Status) && InformationClass == SectionImageInformation)
    {
        Sii = (PSECTION_IMAGE_INFORMATION)InformationBuffer;
        if (Sii->SubSystemMajorVersion >= 6 || (Sii->SubSystemMajorVersion == 6 && Sii->SubSystemMinorVersion > 0)) {
			Sii->SubSystemMajorVersion = 6;
			Sii->SubSystemMinorVersion = 0;
		}
        
        InformationBuffer = Sii;
    }    
    return Status;
}

#define IS_UNKNOWN_INFO_CLASS(Status) \
    ((Status) == STATUS_INVALID_INFO_CLASS || (Status) == STATUS_NOT_IMPLEMENTED)

#define OCA_ProcessHandleSnapshotInformation ((PROCESSINFOCLASS)51)
#define OCA_ProcessHandleTable               ((PROCESSINFOCLASS)58)

#ifndef TOKEN_MANDATORY_POLICY_NO_WRITE_UP
#define TOKEN_MANDATORY_POLICY_NO_WRITE_UP 0x1
#endif

#ifndef SE_GROUP_INTEGRITY
#define SE_GROUP_INTEGRITY 0x00000020L
#endif

#ifndef SE_GROUP_INTEGRITY_ENABLED
#define SE_GROUP_INTEGRITY_ENABLED 0x00000040L
#endif

#ifndef SE_GROUP_LOGON_ID
#define SE_GROUP_LOGON_ID 0xC0000000L
#endif

#ifndef SE_RELABEL_PRIVILEGE
#define SE_RELABEL_PRIVILEGE 32
#endif

typedef struct _OCA_PROCESS_HANDLE_TABLE_ENTRY_INFO
{
    HANDLE HandleValue;
    ULONG_PTR HandleCount;
    ULONG_PTR PointerCount;
    ULONG GrantedAccess;
    ULONG ObjectTypeIndex;
    ULONG HandleAttributes;
    ULONG Reserved;
} OCA_PROCESS_HANDLE_TABLE_ENTRY_INFO, *POCA_PROCESS_HANDLE_TABLE_ENTRY_INFO;

typedef struct _OCA_PROCESS_HANDLE_SNAPSHOT_INFORMATION
{
    ULONG_PTR NumberOfHandles;
    ULONG_PTR Reserved;
    OCA_PROCESS_HANDLE_TABLE_ENTRY_INFO Handles[1];
} OCA_PROCESS_HANDLE_SNAPSHOT_INFORMATION, *POCA_PROCESS_HANDLE_SNAPSHOT_INFORMATION;

typedef NTSTATUS (NTAPI *PFN_NtQueryInformationProcess)(
    IN HANDLE ProcessHandle,
    IN PROCESSINFOCLASS ProcessInformationClass,
    OUT PVOID ProcessInformation,
    IN ULONG ProcessInformationLength,
    OUT PULONG ReturnLength OPTIONAL);

static PFN_NtQueryInformationProcess g_pNtQueryInformationProcessNative = NULL;

NTSTATUS
NTAPI
NtQueryInformationProcessInternal(
    IN HANDLE ProcessHandle,
    IN PROCESSINFOCLASS ProcessInformationClass,
    OUT PVOID ProcessInformation,
    IN ULONG ProcessInformationLength,
    OUT PULONG ReturnLength OPTIONAL);

#define TOKEN_INTEGRITY_TABLE_SIZE 256

typedef struct _TOKEN_INTEGRITY_ENTRY
{
    LUID TokenId;
    ULONG IntegrityRid;
    BOOLEAN Valid;
} TOKEN_INTEGRITY_ENTRY;

static RTL_CRITICAL_SECTION g_TokenIntegrityLock;
static LONG g_TokenIntegrityInit = 0;
static TOKEN_INTEGRITY_ENTRY g_TokenIntegrityTable[TOKEN_INTEGRITY_TABLE_SIZE];
static ULONG g_TokenIntegrityNextSlot = 0;

VOID
NTAPI
NtextInitTokenIntegrityTable(VOID)
{
    if (InterlockedCompareExchange(&g_TokenIntegrityInit, 1, 0) == 0)
    {
        RtlInitializeCriticalSection(&g_TokenIntegrityLock);
        g_TokenIntegrityInit = 2;
    }
}

static VOID
EnsureTokenIntegrityLock(VOID)
{
    if (g_TokenIntegrityInit != 2)
    {
        NtextInitTokenIntegrityTable();
        while (g_TokenIntegrityInit != 2)
            NtYieldExecution();
    }
}

static BOOLEAN
IsMandatoryLabelSid(IN PSID Sid)
{
    static const SID_IDENTIFIER_AUTHORITY MandatoryAuthority = { SECURITY_MANDATORY_LABEL_AUTHORITY };
    PSID_IDENTIFIER_AUTHORITY Auth;

    if (!Sid || !RtlValidSid(Sid))
        return FALSE;

    if (*RtlSubAuthorityCountSid(Sid) != 1)
        return FALSE;

    Auth = RtlIdentifierAuthoritySid(Sid);
    return (memcmp(Auth, &MandatoryAuthority, sizeof(MandatoryAuthority)) == 0);
}

static NTSTATUS
QueryTokenInfoAlloc(
    IN HANDLE Token,
    IN TOKEN_INFORMATION_CLASS InfoClass,
    OUT PVOID *BufferOut,
    OUT PULONG LengthOut OPTIONAL)
{
    ULONG Needed = 0;
    NTSTATUS Status;
    PVOID Buffer;

    *BufferOut = NULL;
    if (LengthOut)
        *LengthOut = 0;

    Status = NtQueryInformationToken(Token, InfoClass, NULL, 0, &Needed);
    if (Status != STATUS_BUFFER_TOO_SMALL && !NT_SUCCESS(Status))
        return Status;

    if (Needed == 0)
        return STATUS_SUCCESS;

    Buffer = RtlAllocateHeap(RtlGetProcessHeap(), 0, Needed);
    if (!Buffer)
        return STATUS_NO_MEMORY;

    Status = NtQueryInformationToken(Token, InfoClass, Buffer, Needed, &Needed);
    if (!NT_SUCCESS(Status))
    {
        RtlFreeHeap(RtlGetProcessHeap(), 0, Buffer);
        return Status;
    }

    *BufferOut = Buffer;
    if (LengthOut)
        *LengthOut = Needed;
    return STATUS_SUCCESS;
}

static BOOLEAN
IsTokenAdminEnabled(IN HANDLE Token)
{
    static const struct {
        UCHAR Revision;
        UCHAR SubAuthorityCount;
        SID_IDENTIFIER_AUTHORITY IdentifierAuthority;
        ULONG SubAuthority[2];
    } AdminsSid = {
        SID_REVISION, 2, { SECURITY_NT_AUTHORITY },
        { SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS }
    };
    PTOKEN_GROUPS Groups = NULL;
    ULONG i;
    BOOLEAN IsAdmin = FALSE;

    if (!NT_SUCCESS(QueryTokenInfoAlloc(Token, TokenGroups, (PVOID *)&Groups, NULL)) || !Groups)
        return FALSE;

    for (i = 0; i < Groups->GroupCount; i++)
    {
        ULONG Attr = Groups->Groups[i].Attributes;
        if ((Attr & SE_GROUP_ENABLED) && !(Attr & SE_GROUP_USE_FOR_DENY_ONLY) &&
            RtlEqualSid(Groups->Groups[i].Sid, (PSID)&AdminsSid))
        {
            IsAdmin = TRUE;
            break;
        }
    }

    RtlFreeHeap(RtlGetProcessHeap(), 0, Groups);
    return IsAdmin;
}

static BOOLEAN
IsTokenRestrictedNative(IN HANDLE Token, OUT PULONG RestrictedCount OPTIONAL)
{
    PTOKEN_GROUPS Restricted = NULL;
    ULONG Count = 0;

    if (NT_SUCCESS(QueryTokenInfoAlloc(Token, TokenRestrictedSids, (PVOID *)&Restricted, NULL)) && Restricted)
    {
        Count = Restricted->GroupCount;
        RtlFreeHeap(RtlGetProcessHeap(), 0, Restricted);
    }

    if (RestrictedCount)
        *RestrictedCount = Count;

    return (Count > 0);
}

static ULONG
InferDefaultIntegrityRid(IN HANDLE Token)
{
    static const SID SystemSid = {
        SID_REVISION, 1, { SECURITY_NT_AUTHORITY }, { SECURITY_LOCAL_SYSTEM_RID }
    };
    PTOKEN_USER User = NULL;
    ULONG Rid = SECURITY_MANDATORY_MEDIUM_RID;

    if (NT_SUCCESS(QueryTokenInfoAlloc(Token, TokenUser, (PVOID *)&User, NULL)) && User)
    {
        if (RtlEqualSid(User->User.Sid, (PSID)&SystemSid))
        {
            RtlFreeHeap(RtlGetProcessHeap(), 0, User);
            return SECURITY_MANDATORY_SYSTEM_RID;
        }
        RtlFreeHeap(RtlGetProcessHeap(), 0, User);
    }

    if (IsTokenAdminEnabled(Token))
        Rid = SECURITY_MANDATORY_HIGH_RID;

    return Rid;
}

static NTSTATUS
GetTokenId(IN HANDLE Token, OUT PLUID TokenId)
{
    TOKEN_STATISTICS Stats;
    ULONG RetLen = 0;
    NTSTATUS Status;
    HANDLE DupToken = NULL;

    Status = NtQueryInformationToken(Token, TokenStatistics, &Stats, sizeof(Stats), &RetLen);
    if (NT_SUCCESS(Status))
    {
        *TokenId = Stats.TokenId;
        return STATUS_SUCCESS;
    }

    if (Status == STATUS_ACCESS_DENIED)
    {
        if (NT_SUCCESS(NtDuplicateObject(NtCurrentProcess(), Token, NtCurrentProcess(),
                                         &DupToken, TOKEN_QUERY, 0, 0)))
        {
            Status = NtQueryInformationToken(DupToken, TokenStatistics, &Stats, sizeof(Stats), &RetLen);
            NtClose(DupToken);
            if (NT_SUCCESS(Status))
            {
                *TokenId = Stats.TokenId;
                return STATUS_SUCCESS;
            }
        }
    }

    return Status;
}

static BOOLEAN
LookupTokenIntegrityRid(IN LUID TokenId, OUT PULONG RidOut)
{
    ULONG i;
    BOOLEAN Found = FALSE;

    EnsureTokenIntegrityLock();
    RtlEnterCriticalSection(&g_TokenIntegrityLock);
    for (i = 0; i < TOKEN_INTEGRITY_TABLE_SIZE; i++)
    {
        if (g_TokenIntegrityTable[i].Valid &&
            g_TokenIntegrityTable[i].TokenId.LowPart == TokenId.LowPart &&
            g_TokenIntegrityTable[i].TokenId.HighPart == TokenId.HighPart)
        {
            *RidOut = g_TokenIntegrityTable[i].IntegrityRid;
            Found = TRUE;
            break;
        }
    }
    RtlLeaveCriticalSection(&g_TokenIntegrityLock);
    return Found;
}

static VOID
StoreTokenIntegrityRid(IN LUID TokenId, IN ULONG Rid)
{
    ULONG i;
    ULONG Slot;

    EnsureTokenIntegrityLock();
    RtlEnterCriticalSection(&g_TokenIntegrityLock);
    for (i = 0; i < TOKEN_INTEGRITY_TABLE_SIZE; i++)
    {
        if (g_TokenIntegrityTable[i].Valid &&
            g_TokenIntegrityTable[i].TokenId.LowPart == TokenId.LowPart &&
            g_TokenIntegrityTable[i].TokenId.HighPart == TokenId.HighPart)
        {
            g_TokenIntegrityTable[i].IntegrityRid = Rid;
            RtlLeaveCriticalSection(&g_TokenIntegrityLock);
            return;
        }
    }

    Slot = g_TokenIntegrityNextSlot % TOKEN_INTEGRITY_TABLE_SIZE;
    g_TokenIntegrityNextSlot = (Slot + 1) % TOKEN_INTEGRITY_TABLE_SIZE;
    g_TokenIntegrityTable[Slot].TokenId = TokenId;
    g_TokenIntegrityTable[Slot].IntegrityRid = Rid;
    g_TokenIntegrityTable[Slot].Valid = TRUE;
    RtlLeaveCriticalSection(&g_TokenIntegrityLock);
}

static BOOLEAN
CallerHasRelabelPrivilege(VOID)
{
    HANDLE CallerToken = NULL;
    PTOKEN_PRIVILEGES Privs = NULL;
    ULONG i;
    BOOLEAN HasPriv = FALSE;
    NTSTATUS Status;

    Status = NtOpenThreadToken(NtCurrentThread(), TOKEN_QUERY, TRUE, &CallerToken);
    if (!NT_SUCCESS(Status))
        Status = NtOpenProcessToken(NtCurrentProcess(), TOKEN_QUERY, &CallerToken);
    if (!NT_SUCCESS(Status))
        return FALSE;

    if (NT_SUCCESS(QueryTokenInfoAlloc(CallerToken, TokenPrivileges, (PVOID *)&Privs, NULL)) && Privs)
    {
        for (i = 0; i < Privs->PrivilegeCount; i++)
        {
            if (Privs->Privileges[i].Luid.LowPart == SE_RELABEL_PRIVILEGE &&
                Privs->Privileges[i].Luid.HighPart == 0 &&
                (Privs->Privileges[i].Attributes & SE_PRIVILEGE_ENABLED))
            {
                HasPriv = TRUE;
                break;
            }
        }
        RtlFreeHeap(RtlGetProcessHeap(), 0, Privs);
    }

    NtClose(CallerToken);
    return HasPriv;
}

static PFN_NtQueryInformationProcess
GetNativeNtQueryInformationProcess(VOID)
{
    PFN_NtQueryInformationProcess Fn = g_pNtQueryInformationProcessNative;
    PVOID NtDllBase = NULL;
    ANSI_STRING ProcName;

    if (Fn)
        return Fn;

    if (NT_SUCCESS(LdrGetDllHandle(NULL, NULL, &NtDllName, &NtDllBase)) && NtDllBase)
    {
        RtlInitAnsiString(&ProcName, "NtQueryInformationProcessNative");
        if (!NT_SUCCESS(LdrGetProcedureAddress(NtDllBase, &ProcName, 0, (PVOID *)&Fn)))
        {
            Fn = NULL;
            RtlInitAnsiString(&ProcName, "NtQueryInformationProcess");
            if (NT_SUCCESS(LdrGetProcedureAddress(NtDllBase, &ProcName, 0, (PVOID *)&Fn)))
            {
                if ((PVOID)Fn == (PVOID)NtQueryInformationProcessInternal)
                    Fn = NULL;
            }
        }
    }

    if (Fn)
        InterlockedCompareExchangePointer((PVOID *)&g_pNtQueryInformationProcessNative, (PVOID)Fn, NULL);

    return g_pNtQueryInformationProcessNative;
}

VOID
NTAPI
NtextHookNtQueryInformationProcess(VOID)
{
#if defined(_M_AMD64)
    /* Windows 8 x64 saves the register arguments first:
       mov [rsp+8],rcx / [rsp+10h],rdx / [rsp+18h],r8 / [rsp+20h],r9; mov r10,rcx; mov eax,imm32 */
    static const BYTE Win8Prologue[] = {
        0x48, 0x89, 0x4C, 0x24, 0x08, 0x48, 0x89, 0x54, 0x24, 0x10,
        0x4C, 0x89, 0x44, 0x24, 0x18, 0x4C, 0x89, 0x4C, 0x24, 0x20,
        0x4C, 0x8B, 0xD1, 0xB8
    };
#endif
    PVOID NtDllBase = NULL;
    ANSI_STRING ProcName;
    PBYTE Stub = NULL;
    SIZE_T CopyLen = 0;
    PVOID Trampoline = NULL;
    SIZE_T RegionSize = 4096;
    PVOID ProtectBase;
    SIZE_T ProtectSize;
    ULONG OldProtect = 0;
    ULONG ReturnLength = 0;
    NTSTATUS Status;

    if (g_pNtQueryInformationProcessNative != NULL)
        return;

    if (!NT_SUCCESS(LdrGetDllHandle(NULL, NULL, &NtDllName, &NtDllBase)) || !NtDllBase)
        return;

    RtlInitAnsiString(&ProcName, "NtQueryInformationProcess");
    if (!NT_SUCCESS(LdrGetProcedureAddress(NtDllBase, &ProcName, 0, (PVOID *)&Stub)) || !Stub)
        return;

    Status = ((PFN_NtQueryInformationProcess)Stub)(NtCurrentProcess(),
                                                   OCA_ProcessHandleTable,
                                                   NULL,
                                                   0,
                                                   &ReturnLength);
    if (!IS_UNKNOWN_INFO_CLASS(Status))
        return;

#if defined(_M_AMD64)
    if (Stub[0] == 0x4C && Stub[1] == 0x8B && Stub[2] == 0xD1 &&
        Stub[3] == 0xB8 && Stub[8] == 0x0F && Stub[9] == 0x05 && Stub[10] == 0xC3)
    {
        CopyLen = 11;
    }
    else if (RtlCompareMemory(Stub, Win8Prologue, sizeof(Win8Prologue)) == sizeof(Win8Prologue) &&
             Stub[28] == 0x0F && Stub[29] == 0x05 && Stub[30] == 0xC3)
    {
        CopyLen = 31;
    }
#elif defined(_M_IX86)
    if (Stub[0] == 0xB8 && Stub[5] == 0x33 && Stub[6] == 0xC9 &&
        Stub[18] == 0xC2 && Stub[19] == 0x14 && Stub[20] == 0x00)
    {
        CopyLen = 21;
    }
    else if (Stub[0] == 0xB8 && Stub[5] == 0xBA &&
             Stub[10] == 0xFF && Stub[11] == 0x12 &&
             Stub[12] == 0xC2 && Stub[13] == 0x14 && Stub[14] == 0x00)
    {
        CopyLen = 15;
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

    RtlCopyMemory(Trampoline, Stub, CopyLen);
    NtFlushInstructionCache(NtCurrentProcess(), Trampoline, CopyLen);

    ProtectBase = Trampoline;
    ProtectSize = RegionSize;
    NtProtectVirtualMemory(NtCurrentProcess(), &ProtectBase, &ProtectSize, PAGE_EXECUTE_READ, &OldProtect);

    InterlockedCompareExchangePointer((PVOID *)&g_pNtQueryInformationProcessNative, Trampoline, NULL);

    ProtectBase = Stub;
    ProtectSize = 32;
    Status = NtProtectVirtualMemory(NtCurrentProcess(), &ProtectBase, &ProtectSize, PAGE_EXECUTE_READWRITE, &OldProtect);
    if (!NT_SUCCESS(Status))
        return;

#if defined(_M_AMD64)
    {
        ULONG_PTR Target = (ULONG_PTR)NtQueryInformationProcessInternal;
        Stub[0] = 0x48;
        Stub[1] = 0xB8;
        RtlCopyMemory(Stub + 2, &Target, sizeof(Target));
        Stub[10] = 0xFF;
        Stub[11] = 0xE0;
    }
#elif defined(_M_IX86)
    {
        LONG Rel = (LONG)((ULONG_PTR)NtQueryInformationProcessInternal - ((ULONG_PTR)Stub + 5));
        Stub[0] = 0xE9;
        RtlCopyMemory(Stub + 1, &Rel, sizeof(Rel));
    }
#endif

    NtFlushInstructionCache(NtCurrentProcess(), Stub, 16);
    NtProtectVirtualMemory(NtCurrentProcess(), &ProtectBase, &ProtectSize, OldProtect, &OldProtect);
}

VOID
NTAPI
NtextDisableKernel32NoSandbox(VOID)
{
    UNICODE_STRING Kernel32Name;
    PVOID K32Base = NULL;
    PIMAGE_DOS_HEADER Dos;
    PIMAGE_NT_HEADERS Nt;
    PIMAGE_SECTION_HEADER Sec;
    WORD i;
    WCHAR Pattern[14];
    SIZE_T PatternBytes = sizeof(Pattern);

    RtlInitUnicodeString(&Kernel32Name, L"kernel32.dll");
    if (!NT_SUCCESS(LdrGetDllHandle(NULL, NULL, &Kernel32Name, &K32Base)) || !K32Base)
        return;

    Dos = (PIMAGE_DOS_HEADER)K32Base;
    if (Dos->e_magic != IMAGE_DOS_SIGNATURE)
        return;

    Nt = (PIMAGE_NT_HEADERS)((PBYTE)K32Base + Dos->e_lfanew);
    if (Nt->Signature != IMAGE_NT_SIGNATURE)
        return;

    /*
     * Prebuilt OCA kernel32.dll appends L" --no-sandbox" to Chromium-based
     * processes unless -enable-sandbox is present. Null-terminating that
     * template string in-process disables the forced injection while keeping
     * kernel32's stack-size adjustment intact and kernel32.dll untouched on disk.
     */
    Pattern[0] = L' ';  Pattern[1] = L'-';  Pattern[2] = L'-';
    Pattern[3] = L'n';  Pattern[4] = L'o';  Pattern[5] = L'-';
    Pattern[6] = L's';  Pattern[7] = L'a';  Pattern[8] = L'n';
    Pattern[9] = L'd';  Pattern[10] = L'b'; Pattern[11] = L'o';
    Pattern[12] = L'x'; Pattern[13] = 0;

    Sec = IMAGE_FIRST_SECTION(Nt);
    for (i = 0; i < Nt->FileHeader.NumberOfSections; i++, Sec++)
    {
        PBYTE Base;
        SIZE_T Size;
        SIZE_T Off;

        if (!(Sec->Characteristics & (IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_READ)))
            continue;
        if (Sec->Name[0] == '.' &&
            ((Sec->Name[1] == 'r' && Sec->Name[2] == 's') ||
             (Sec->Name[1] == 'r' && Sec->Name[2] == 'e')))
        {
            continue;
        }

        Size = Sec->Misc.VirtualSize ? Sec->Misc.VirtualSize : Sec->SizeOfRawData;
        if (Size < PatternBytes)
            continue;

        Base = (PBYTE)K32Base + Sec->VirtualAddress;
        for (Off = 0; Off + PatternBytes <= Size; Off += sizeof(WCHAR))
        {
            if (RtlCompareMemory(Base + Off, Pattern, PatternBytes) == PatternBytes)
            {
                PVOID ProtectBase = Base + Off;
                SIZE_T ProtectSize = sizeof(WCHAR);
                ULONG OldProtect = 0;

                if (NT_SUCCESS(NtProtectVirtualMemory(NtCurrentProcess(),
                                                      &ProtectBase,
                                                      &ProtectSize,
                                                      PAGE_EXECUTE_READWRITE,
                                                      &OldProtect)))
                {
                    *(WCHAR *)(Base + Off) = 0;
                    NtProtectVirtualMemory(NtCurrentProcess(),
                                           &ProtectBase,
                                           &ProtectSize,
                                           OldProtect,
                                           &OldProtect);
                }
                return;
            }
        }
    }
}

static NTSTATUS
QueryProcessHandleList(
    IN HANDLE ProcessHandle,
    IN PROCESSINFOCLASS ProcessInformationClass,
    OUT PVOID ProcessInformation,
    IN ULONG ProcessInformationLength,
    OUT PULONG ReturnLength OPTIONAL)
{
    PFN_NtQueryInformationProcess NativeQuery;
    ULONG_PTR TargetPid;
    PVOID SysBuf = NULL;
    ULONG SysBufLen = 256 * 1024;
    ULONG SysRetLen = 0;
    BOOLEAN UseExtended = TRUE;
    NTSTATUS Status;
    ULONG MatchCount = 0;
    ULONG Needed;
    ULONG_PTR i;

    if (ProcessHandle == NtCurrentProcess())
    {
        TargetPid = (ULONG_PTR)NtCurrentTeb()->ClientId.UniqueProcess;
    }
    else
    {
        PROCESS_BASIC_INFORMATION Pbi;
        ULONG PbiRet = 0;

        NativeQuery = GetNativeNtQueryInformationProcess();
        if (!NativeQuery)
            return STATUS_NOT_IMPLEMENTED;

        Status = NativeQuery(ProcessHandle, ProcessBasicInformation, &Pbi, sizeof(Pbi), &PbiRet);
        if (!NT_SUCCESS(Status))
            return Status;

        TargetPid = Pbi.UniqueProcessId;
    }

    for (;;)
    {
        SysBuf = RtlAllocateHeap(RtlGetProcessHeap(), 0, SysBufLen);
        if (!SysBuf)
            return STATUS_NO_MEMORY;

        Status = NtQuerySystemInformation(
            UseExtended ? SystemExtendedHandleInformation : SystemHandleInformation,
            SysBuf,
            SysBufLen,
            &SysRetLen);

        if (IS_UNKNOWN_INFO_CLASS(Status) && UseExtended)
        {
            RtlFreeHeap(RtlGetProcessHeap(), 0, SysBuf);
            SysBuf = NULL;
            UseExtended = FALSE;
            continue;
        }

        if (Status == STATUS_INFO_LENGTH_MISMATCH)
        {
            RtlFreeHeap(RtlGetProcessHeap(), 0, SysBuf);
            SysBuf = NULL;
            if (SysBufLen >= 64 * 1024 * 1024)
                return STATUS_NO_MEMORY;
            SysBufLen = (SysRetLen > SysBufLen) ? (SysRetLen + 65536) : (SysBufLen * 2);
            continue;
        }

        break;
    }

    if (!NT_SUCCESS(Status))
    {
        if (SysBuf)
            RtlFreeHeap(RtlGetProcessHeap(), 0, SysBuf);
        return Status;
    }

    if (UseExtended)
    {
        PSYSTEM_HANDLE_INFORMATION_EX ExInfo = (PSYSTEM_HANDLE_INFORMATION_EX)SysBuf;
        for (i = 0; i < ExInfo->Count; i++)
        {
            if (ExInfo->Handle[i].UniqueProcessId == TargetPid)
                MatchCount++;
        }
    }
    else
    {
        PSYSTEM_HANDLE_INFORMATION Info = (PSYSTEM_HANDLE_INFORMATION)SysBuf;
        for (i = 0; i < Info->NumberOfHandles; i++)
        {
            if ((ULONG_PTR)Info->Handles[i].UniqueProcessId == TargetPid)
                MatchCount++;
        }
    }

    if (ProcessInformationClass == OCA_ProcessHandleTable)
    {
        Needed = MatchCount * sizeof(ULONG);
        if (ReturnLength)
            *ReturnLength = Needed;

        if (Needed == 0)
        {
            RtlFreeHeap(RtlGetProcessHeap(), 0, SysBuf);
            return STATUS_SUCCESS;
        }

        if (!ProcessInformation || ProcessInformationLength < Needed)
        {
            RtlFreeHeap(RtlGetProcessHeap(), 0, SysBuf);
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        {
            PULONG OutHandles = (PULONG)ProcessInformation;
            ULONG OutIdx = 0;

            if (UseExtended)
            {
                PSYSTEM_HANDLE_INFORMATION_EX ExInfo = (PSYSTEM_HANDLE_INFORMATION_EX)SysBuf;
                for (i = 0; i < ExInfo->Count && OutIdx < MatchCount; i++)
                {
                    if (ExInfo->Handle[i].UniqueProcessId == TargetPid)
                        OutHandles[OutIdx++] = (ULONG)ExInfo->Handle[i].HandleValue;
                }
            }
            else
            {
                PSYSTEM_HANDLE_INFORMATION Info = (PSYSTEM_HANDLE_INFORMATION)SysBuf;
                for (i = 0; i < Info->NumberOfHandles && OutIdx < MatchCount; i++)
                {
                    if ((ULONG_PTR)Info->Handles[i].UniqueProcessId == TargetPid)
                        OutHandles[OutIdx++] = (ULONG)Info->Handles[i].HandleValue;
                }
            }

            if (ReturnLength)
                *ReturnLength = OutIdx * sizeof(ULONG);
        }
    }
    else
    {
        Needed = (ULONG)(FIELD_OFFSET(OCA_PROCESS_HANDLE_SNAPSHOT_INFORMATION, Handles) +
                         MatchCount * sizeof(OCA_PROCESS_HANDLE_TABLE_ENTRY_INFO));
        if (ReturnLength)
            *ReturnLength = Needed;

        if (!ProcessInformation || ProcessInformationLength < Needed)
        {
            RtlFreeHeap(RtlGetProcessHeap(), 0, SysBuf);
            return STATUS_INFO_LENGTH_MISMATCH;
        }

        {
            POCA_PROCESS_HANDLE_SNAPSHOT_INFORMATION Snap =
                (POCA_PROCESS_HANDLE_SNAPSHOT_INFORMATION)ProcessInformation;
            ULONG OutIdx = 0;

            Snap->NumberOfHandles = MatchCount;
            Snap->Reserved = 0;

            if (UseExtended)
            {
                PSYSTEM_HANDLE_INFORMATION_EX ExInfo = (PSYSTEM_HANDLE_INFORMATION_EX)SysBuf;
                for (i = 0; i < ExInfo->Count && OutIdx < MatchCount; i++)
                {
                    if (ExInfo->Handle[i].UniqueProcessId == TargetPid)
                    {
                        POCA_PROCESS_HANDLE_TABLE_ENTRY_INFO Dst = &Snap->Handles[OutIdx++];
                        Dst->HandleValue = (HANDLE)ExInfo->Handle[i].HandleValue;
                        Dst->HandleCount = 1;
                        Dst->PointerCount = 1;
                        Dst->GrantedAccess = ExInfo->Handle[i].GrantedAccess;
                        Dst->ObjectTypeIndex = ExInfo->Handle[i].ObjectTypeIndex;
                        Dst->HandleAttributes = ExInfo->Handle[i].HandleAttributes;
                        Dst->Reserved = 0;
                    }
                }
            }
            else
            {
                PSYSTEM_HANDLE_INFORMATION Info = (PSYSTEM_HANDLE_INFORMATION)SysBuf;
                for (i = 0; i < Info->NumberOfHandles && OutIdx < MatchCount; i++)
                {
                    if ((ULONG_PTR)Info->Handles[i].UniqueProcessId == TargetPid)
                    {
                        POCA_PROCESS_HANDLE_TABLE_ENTRY_INFO Dst = &Snap->Handles[OutIdx++];
                        Dst->HandleValue = (HANDLE)(ULONG_PTR)Info->Handles[i].HandleValue;
                        Dst->HandleCount = 1;
                        Dst->PointerCount = 1;
                        Dst->GrantedAccess = Info->Handles[i].GrantedAccess;
                        Dst->ObjectTypeIndex = Info->Handles[i].ObjectTypeIndex;
                        Dst->HandleAttributes = Info->Handles[i].HandleAttributes;
                        Dst->Reserved = 0;
                    }
                }
            }

            Snap->NumberOfHandles = OutIdx;
        }
    }

    RtlFreeHeap(RtlGetProcessHeap(), 0, SysBuf);
    return STATUS_SUCCESS;
}

NTSTATUS
NTAPI
NtQueryInformationProcessInternal(
    IN HANDLE ProcessHandle,
    IN PROCESSINFOCLASS ProcessInformationClass,
    OUT PVOID ProcessInformation,
    IN ULONG ProcessInformationLength,
    OUT PULONG ReturnLength OPTIONAL)
{
    PFN_NtQueryInformationProcess NativeQuery;
    NTSTATUS Status;

    NativeQuery = GetNativeNtQueryInformationProcess();
    if (!NativeQuery)
        return STATUS_NOT_IMPLEMENTED;

    Status = NativeQuery(ProcessHandle,
                         ProcessInformationClass,
                         ProcessInformation,
                         ProcessInformationLength,
                         ReturnLength);
    if (!IS_UNKNOWN_INFO_CLASS(Status))
        return Status;

    /* Classes added in Windows 8 / 8.1; emulated only where the kernel lacks them */
    if (ProcessInformationClass == OCA_ProcessHandleTable ||
        ProcessInformationClass == OCA_ProcessHandleSnapshotInformation)
    {
        return QueryProcessHandleList(ProcessHandle,
                                      ProcessInformationClass,
                                      ProcessInformation,
                                      ProcessInformationLength,
                                      ReturnLength);
    }

    return Status;
}

/******************************************************************************
*  NtQueryInformationToken		[NTDLL.@]
*  ZwQueryInformationToken		[NTDLL.@]
*/
NTSTATUS 
WINAPI 
NtQueryInformationTokenInternal(
	HANDLE token,
	TOKEN_INFORMATION_CLASS tokeninfoclass,
	PVOID tokeninfo,
	ULONG tokeninfolength,
	PULONG retlen )
{
    NTSTATUS status;
    ULONG required;

    status = NtQueryInformationToken(token,
                                     tokeninfoclass,
                                     tokeninfo,
                                     tokeninfolength,
                                     retlen);
    if (!IS_UNKNOWN_INFO_CLASS(status))
        return status;

    switch (tokeninfoclass)
    {
        case TokenElevationType:
        {
            required = sizeof(TOKEN_ELEVATION_TYPE);
            if (retlen) *retlen = required;
            if (!tokeninfo || tokeninfolength < required)
                return STATUS_BUFFER_TOO_SMALL;
            /* Full and Limited mean one half of a UAC token pair. There is no UAC
               here, so administrators get Default too, as with UAC turned off */
            *(TOKEN_ELEVATION_TYPE *)tokeninfo = TokenElevationTypeDefault;
            return STATUS_SUCCESS;
        }

        case TokenElevation:
        {
            required = sizeof(TOKEN_ELEVATION);
            if (retlen) *retlen = required;
            if (!tokeninfo || tokeninfolength < required)
                return STATUS_BUFFER_TOO_SMALL;
            ((PTOKEN_ELEVATION)tokeninfo)->TokenIsElevated = IsTokenAdminEnabled(token) ? 1 : 0;
            return STATUS_SUCCESS;
        }

        case TokenHasRestrictions:
        case TokenIsRestricted:
        {
            required = sizeof(DWORD);
            if (retlen) *retlen = required;
            if (!tokeninfo || tokeninfolength < required)
                return STATUS_BUFFER_TOO_SMALL;
            *(DWORD *)tokeninfo = IsTokenRestrictedNative(token, NULL) ? 1 : 0;
            return STATUS_SUCCESS;
        }

        case TokenMandatoryPolicy:
        {
            required = sizeof(TOKEN_MANDATORY_POLICY);
            if (retlen) *retlen = required;
            if (!tokeninfo || tokeninfolength < required)
                return STATUS_BUFFER_TOO_SMALL;
            ((PTOKEN_MANDATORY_POLICY)tokeninfo)->Policy = TOKEN_MANDATORY_POLICY_NO_WRITE_UP;
            return STATUS_SUCCESS;
        }

        case TokenIntegrityLevel:
        {
            LUID TokenId;
            ULONG Rid = SECURITY_MANDATORY_MEDIUM_RID;
            SID IntegritySid = { SID_REVISION, 1, { SECURITY_MANDATORY_LABEL_AUTHORITY }, { 0 } };
            PTOKEN_MANDATORY_LABEL Label = (PTOKEN_MANDATORY_LABEL)tokeninfo;

            status = GetTokenId(token, &TokenId);
            if (!NT_SUCCESS(status))
                return status;

            if (!LookupTokenIntegrityRid(TokenId, &Rid))
                Rid = InferDefaultIntegrityRid(token);

            required = sizeof(TOKEN_MANDATORY_LABEL) + sizeof(SID);
            if (retlen) *retlen = required;
            if (!tokeninfo || tokeninfolength < required)
                return STATUS_BUFFER_TOO_SMALL;

            IntegritySid.SubAuthority[0] = Rid;
            Label->Label.Sid = (PSID)(Label + 1);
            Label->Label.Attributes = SE_GROUP_INTEGRITY | SE_GROUP_INTEGRITY_ENABLED;
            RtlCopyMemory(Label->Label.Sid, &IntegritySid, sizeof(SID));
            return STATUS_SUCCESS;
        }

        case TokenAppContainerSid:
        {
            required = sizeof(TOKEN_APPCONTAINER_INFORMATION);
            if (retlen) *retlen = required;
            if (!tokeninfo || tokeninfolength < required)
                return STATUS_BUFFER_TOO_SMALL;
            ((PTOKEN_APPCONTAINER_INFORMATION)tokeninfo)->TokenAppContainer = NULL;
            return STATUS_SUCCESS;
        }

        case TokenIsAppContainer:
        {
            required = sizeof(DWORD);
            if (retlen) *retlen = required;
            if (!tokeninfo || tokeninfolength < required)
                return STATUS_BUFFER_TOO_SMALL;
            *(DWORD *)tokeninfo = 0;
            return STATUS_SUCCESS;
        }

        case TokenLogonSid:
        {
            PTOKEN_GROUPS AllGroups = NULL;
            PSID_AND_ATTRIBUTES Found = NULL;
            ULONG i;
            ULONG SidLen;
            PTOKEN_GROUPS OutGroups = (PTOKEN_GROUPS)tokeninfo;

            status = QueryTokenInfoAlloc(token, TokenGroups, (PVOID *)&AllGroups, NULL);
            if (!NT_SUCCESS(status))
                return status;

            if (AllGroups)
            {
                for (i = 0; i < AllGroups->GroupCount; i++)
                {
                    if ((AllGroups->Groups[i].Attributes & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID)
                    {
                        Found = &AllGroups->Groups[i];
                        break;
                    }
                }
            }

            if (!Found || !Found->Sid || !RtlValidSid(Found->Sid))
            {
                if (AllGroups)
                    RtlFreeHeap(RtlGetProcessHeap(), 0, AllGroups);
                return STATUS_NOT_FOUND;
            }

            SidLen = RtlLengthSid(Found->Sid);
            required = sizeof(TOKEN_GROUPS) + SidLen;
            if (retlen) *retlen = required;
            if (!tokeninfo || tokeninfolength < required)
            {
                RtlFreeHeap(RtlGetProcessHeap(), 0, AllGroups);
                return STATUS_BUFFER_TOO_SMALL;
            }

            OutGroups->GroupCount = 1;
            OutGroups->Groups[0].Attributes = Found->Attributes;
            OutGroups->Groups[0].Sid = (PSID)(OutGroups + 1);
            RtlCopySid(SidLen, OutGroups->Groups[0].Sid, Found->Sid);
            RtlFreeHeap(RtlGetProcessHeap(), 0, AllGroups);
            return STATUS_SUCCESS;
        }

        default:
            return status;
    }
}

/******************************************************************************
*  NtSetInformationToken		[NTDLL.@]
*  ZwSetInformationToken		[NTDLL.@]
*/
NTSTATUS 
WINAPI 
NtSetInformationTokenInternal(
    HANDLE TokenHandle,
    TOKEN_INFORMATION_CLASS TokenInformationClass,
    PVOID TokenInformation,
    ULONG TokenInformationLength
)
{
    NTSTATUS Status;

    // Emulate it only when the kernel does not know the class
    Status = NtSetInformationToken(TokenHandle,
                                   TokenInformationClass,
                                   TokenInformation,
                                   TokenInformationLength);
    if (!IS_UNKNOWN_INFO_CLASS(Status))
        return Status;

    if (TokenInformationClass == TokenIntegrityLevel)
    {
        PTOKEN_MANDATORY_LABEL Label = (PTOKEN_MANDATORY_LABEL)TokenInformation;
        LUID TokenId;
        ULONG CurrentRid;
        ULONG NewRid;

        if (!Label || TokenInformationLength < sizeof(TOKEN_MANDATORY_LABEL))
            return STATUS_INFO_LENGTH_MISMATCH;

        if (!IsMandatoryLabelSid(Label->Label.Sid))
            return STATUS_INVALID_PARAMETER;

        NewRid = *RtlSubAuthoritySid(Label->Label.Sid, 0);

        Status = GetTokenId(TokenHandle, &TokenId);
        if (NT_SUCCESS(Status))
        {
            if (!LookupTokenIntegrityRid(TokenId, &CurrentRid))
                CurrentRid = InferDefaultIntegrityRid(TokenHandle);

            if (NewRid > CurrentRid && !CallerHasRelabelPrivilege())
                return STATUS_PRIVILEGE_NOT_HELD;

            StoreTokenIntegrityRid(TokenId, NewRid);
            return STATUS_SUCCESS;
        }

        if (Status == STATUS_ACCESS_DENIED)
            return STATUS_SUCCESS;

        return Status;
    }

    if (TokenInformationClass == TokenMandatoryPolicy)
    {
        if (!TokenInformation || TokenInformationLength < sizeof(TOKEN_MANDATORY_POLICY))
            return STATUS_INFO_LENGTH_MISMATCH;
        return STATUS_SUCCESS;
    }

    return Status;
}

/******************************************************************************
 *              NtQueryInformationThread  (NTDLL.@)
 *              ZwQueryInformationThread  (NTDLL.@)
 */
NTSTATUS 
WINAPI 
NtQueryInformationThreadInternal( 
	HANDLE handle, 
	THREADINFOCLASS class,
    void *data, 
	ULONG length, 
	ULONG *ret_len 
)
{
	NTSTATUS Status = STATUS_SUCCESS;
	
	switch(class)
	{
    case ThreadGroupInformation:
        {
            const ULONG_PTR affinity_mask = get_system_affinity_mask();
            GROUP_AFFINITY affinity;

            memset(&affinity, 0, sizeof(affinity));
            affinity.Group = 0; /* Wine only supports max 64 processors */

			affinity.Mask = affinity_mask;
            if (data) memcpy( data, &affinity, min( length, sizeof(affinity) ));
            if (ret_len) *ret_len = min( length, sizeof(affinity) );
		}
        break;	
	default:
		return NtQueryInformationThread(handle,
										class,
										data,
										length,
										ret_len);
	}
	return Status;
}

/******************************************************************************
 * NtSetInformationProcess [NTDLL.@]
 * ZwSetInformationProcess [NTDLL.@]
 */
NTSTATUS 
WINAPI 
NtSetInformationProcessInternal(
	IN HANDLE ProcessHandle,
	IN PROCESSINFOCLASS ProcessInformationClass,
	IN PVOID ProcessInformation,
	IN ULONG ProcessInformationLength)
{
    NTSTATUS Status = STATUS_SUCCESS;
	
    switch (ProcessInformationClass)
    {
    case ProcessExecuteFlags:
        if (ProcessInformationLength != sizeof(ULONG))
            return STATUS_INVALID_PARAMETER;
        else if (execute_flags & MEM_EXECUTE_OPTION_PERMANENT)
            return STATUS_ACCESS_DENIED;
        else
        {
            BOOL enable;
            switch (*(ULONG *)ProcessInformation & (MEM_EXECUTE_OPTION_ENABLE|MEM_EXECUTE_OPTION_DISABLE))
            {
            case MEM_EXECUTE_OPTION_ENABLE:
                enable = TRUE;
                break;
            case MEM_EXECUTE_OPTION_DISABLE:
                enable = FALSE;
                break;
            default:
                return STATUS_INVALID_PARAMETER;
            }
            execute_flags = *(ULONG *)ProcessInformation;
        }
        break;
	default:
		return NtSetInformationProcess(ProcessHandle,
									  ProcessInformationClass,
									  ProcessInformation,
									  ProcessInformationLength);
	}
	
	return Status;
}

ULONG 
NTAPI 
NtGetCurrentProcessorNumber() 	
{
	NTSTATUS st;
	PVOID ProcessorNumberHandle;
		
	st = LdrLoadDll(NULL, NULL, &NtDllName, &ProcessorNumberHandle);
		
	if (!NT_SUCCESS(st)) {
		DbgPrint("NtGetCurrentProcessorNumber: Ntdll.dll not found.  Status=%x\n", st);
		return st;
	}	
		
	st = LdrGetProcedureAddress (ProcessorNumberHandle,
								&NtGetpCurrentProcessorNumberProcName,
								0,
								(PVOID*)&NtGetpCurrentProcessorNumber);
									
	if (!NT_SUCCESS(st)) {
		return RtlpGetCurrentProcessorNumber();
	}	

	return (*NtGetpCurrentProcessorNumber)();
}