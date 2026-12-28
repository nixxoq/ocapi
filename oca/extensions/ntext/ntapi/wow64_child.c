/*++

Copyright (c) 2026 Shorthorn Project

Module Name:

    wow64_child.c

Abstract:

    Make the 32-bit ntdll of a suspended WOW64 child visible to its parent.

    Since Windows Vista the kernel maps the 32-bit ntdll when it creates a WOW64
    process. On NT 5.2 x64 wow64.dll does that later, on the first thread of the
    process

    When a 32-bit process reads its own ntdll range in such a child, run the
    child just until wow64.dll has mapped the 32-bit ntdll, suspend it again and
    repeat the read. No 32-bit code has run in the child at that point. Chromium
    did the same for XP x64 / 2003 x64 (sandbox/win/src/Wow64.cc) until it
    dropped these systems.

    The wait cannot be done in CreateProcess: a broker first gives the initial
    thread an impersonation token, without which the locked-down child may not be
    able to open its DLLs.

    ntext.spec exports NtReadVirtualMemoryInternal under the native name.
    kernel32 imports it from ntext.

--*/

#include <main.h>

NTSTATUS
NTAPI
NtReadVirtualMemoryInternal(
    IN HANDLE ProcessHandle,
    IN PVOID BaseAddress,
    OUT PVOID Buffer,
    IN SIZE_T NumberOfBytesToRead,
    OUT PSIZE_T NumberOfBytesRead OPTIONAL);

#if defined(_M_IX86)

#define WOW64_CHILD_TIMEOUT_MS  10000

/* Offsets of the child's handles in MapViewHook */
#define HOOK_MAP_SERVICE        4
#define HOOK_MAPPED_EVENT       21
#define HOOK_CONTINUE_EVENT     26
#define HOOK_WAIT_SERVICE       37

static const UCHAR MapViewHook[] =
{
    0x4C, 0x8B, 0xD1,                   /* mov r10, rcx */
    0xB8, 0, 0, 0, 0,                   /* mov eax, NtMapViewOfSection */
    0x0F, 0x05,                         /* syscall */
    0x48, 0x83, 0xEC, 0x38,             /* sub rsp, 38h */
    0x48, 0x89, 0x44, 0x24, 0x30,       /* mov [rsp+30h], rax */
    0x41, 0xBA, 0, 0, 0, 0,             /* mov r10d, mapped event */
    0xBA, 0, 0, 0, 0,                   /* mov edx, continue event */
    0x45, 0x33, 0xC0,                   /* xor r8d, r8d */
    0x45, 0x33, 0xC9,                   /* xor r9d, r9d */
    0xB8, 0, 0, 0, 0,                   /* mov eax, NtSignalAndWaitForSingleObject */
    0x0F, 0x05,                         /* syscall */
    0x48, 0x8B, 0x44, 0x24, 0x30,       /* mov rax, [rsp+30h] */
    0x48, 0x83, 0xC4, 0x38,             /* add rsp, 38h */
    0xC3                                /* ret */
};

static BOOLEAN
IsNativeStub(const UCHAR *Stub)
{
    return Stub != NULL &&
           Stub[0] == 0x4C && Stub[1] == 0x8B && Stub[2] == 0xD1 && Stub[3] == 0xB8 &&
           Stub[8] == 0x0F && Stub[9] == 0x05 && Stub[10] == 0xC3;
}

static PUCHAR
FindNative64Ntdll(VOID)
{
    MEMORY_BASIC_INFORMATION Info;
    PUCHAR Address = NULL;
    PUCHAR Next;

    while (NT_SUCCESS(NtQueryVirtualMemory(NtCurrentProcess(), Address, MemoryBasicInformation,
                                           &Info, sizeof(Info), NULL)))
    {
        if (Info.State == MEM_COMMIT && Info.Type == MEM_IMAGE &&
            Info.BaseAddress == Info.AllocationBase && Info.RegionSize >= 0x400 &&
            Info.Protect == PAGE_READONLY)
        {
            PUCHAR Base = (PUCHAR)Info.BaseAddress;
            PIMAGE_DOS_HEADER Dos = (PIMAGE_DOS_HEADER)Base;

            if (Dos->e_magic == IMAGE_DOS_SIGNATURE && Dos->e_lfanew > 0 &&
                Dos->e_lfanew + sizeof(IMAGE_NT_HEADERS64) <= Info.RegionSize)
            {
                PIMAGE_NT_HEADERS64 Nt = (PIMAGE_NT_HEADERS64)(Base + Dos->e_lfanew);

                if (Nt->Signature == IMAGE_NT_SIGNATURE &&
                    Nt->FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 &&
                    Nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress)
                {
                    PIMAGE_EXPORT_DIRECTORY Export = (PIMAGE_EXPORT_DIRECTORY)
                        (Base + Nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress);

                    if (_stricmp((const char *)Base + Export->Name, "ntdll.dll") == 0)
                        return Base;
                }
            }
        }

        Next = (PUCHAR)Info.BaseAddress + Info.RegionSize;
        if (Next <= Address)
            break;
        Address = Next;
    }

    return NULL;
}

static PUCHAR
FindNative64Export(PUCHAR Base, const char *Name)
{
    PIMAGE_NT_HEADERS64 Nt = (PIMAGE_NT_HEADERS64)(Base + ((PIMAGE_DOS_HEADER)Base)->e_lfanew);
    PIMAGE_EXPORT_DIRECTORY Export = (PIMAGE_EXPORT_DIRECTORY)
        (Base + Nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress);
    PULONG Names = (PULONG)(Base + Export->AddressOfNames);
    PULONG Functions = (PULONG)(Base + Export->AddressOfFunctions);
    PUSHORT Ordinals = (PUSHORT)(Base + Export->AddressOfNameOrdinals);
    ULONG i;

    for (i = 0; i < Export->NumberOfNames; i++)
    {
        if (strcmp((const char *)Base + Names[i], Name) == 0)
            return Base + Functions[Ordinals[i]];
    }

    return NULL;
}

static NTSTATUS
OpenInitialThread(HANDLE ProcessHandle, PHANDLE ThreadHandle)
{
    PROCESS_BASIC_INFORMATION Basic;
    OBJECT_ATTRIBUTES ObjectAttributes;
    PSYSTEM_PROCESS_INFORMATION Process;
    PSYSTEM_THREAD_INFORMATION Thread;
    PVOID Buffer = NULL;
    ULONG Length = 0x20000;
    NTSTATUS Status;

    Status = NtQueryInformationProcess(ProcessHandle, ProcessBasicInformation, &Basic, sizeof(Basic), NULL);
    if (!NT_SUCCESS(Status))
        return Status;

    for (;;)
    {
        Buffer = RtlAllocateHeap(RtlGetProcessHeap(), 0, Length);
        if (!Buffer)
            return STATUS_NO_MEMORY;

        Status = NtQuerySystemInformation(SystemProcessInformation, Buffer, Length, NULL);
        if (Status != STATUS_INFO_LENGTH_MISMATCH || Length >= 0x1000000)
            break;

        RtlFreeHeap(RtlGetProcessHeap(), 0, Buffer);
        Length *= 2;
    }

    if (NT_SUCCESS(Status))
    {
        Status = STATUS_NOT_FOUND;
        Process = (PSYSTEM_PROCESS_INFORMATION)Buffer;

        for (;;)
        {
            if ((ULONG_PTR)Process->UniqueProcessId == (ULONG_PTR)Basic.UniqueProcessId)
            {
                if (Process->NumberOfThreads == 1)
                {
                    Thread = (PSYSTEM_THREAD_INFORMATION)(Process + 1);
                    InitializeObjectAttributes(&ObjectAttributes, NULL, 0, NULL, NULL);
                    Status = NtOpenThread(ThreadHandle, THREAD_SUSPEND_RESUME, &ObjectAttributes, &Thread->ClientId);
                }
                break;
            }

            if (Process->NextEntryOffset == 0)
                break;
            Process = (PSYSTEM_PROCESS_INFORMATION)((PUCHAR)Process + Process->NextEntryOffset);
        }
    }

    RtlFreeHeap(RtlGetProcessHeap(), 0, Buffer);
    return Status;
}

static BOOLEAN
IsMappedInChild(HANDLE ProcessHandle, PVOID Address)
{
    UCHAR Byte;
    SIZE_T Read = 0;

    return NT_SUCCESS(NtReadVirtualMemory(ProcessHandle, Address, &Byte, sizeof(Byte), &Read)) && Read == sizeof(Byte);
}

static BOOLEAN
WriteChildCode(HANDLE ProcessHandle, PVOID Address, const VOID *Code, SIZE_T Size)
{
    PVOID ProtectBase = Address;
    SIZE_T ProtectSize = Size;
    SIZE_T Written = 0;
    ULONG OldProtect;
    BOOLEAN Success;

    if (!NT_SUCCESS(NtProtectVirtualMemory(ProcessHandle, &ProtectBase, &ProtectSize, PAGE_EXECUTE_READWRITE, &OldProtect)))
        return FALSE;

    Success = NT_SUCCESS(NtWriteVirtualMemory(ProcessHandle, Address, (PVOID)Code, Size, &Written)) && Written == Size;
    NtProtectVirtualMemory(ProcessHandle, &ProtectBase, &ProtectSize, OldProtect, &OldProtect);
    NtFlushInstructionCache(ProcessHandle, Address, Size);
    return Success;
}

static BOOLEAN
RunUntilNtdllMapped(HANDLE ProcessHandle, HANDLE ThreadHandle, PVOID NtdllBase)
{
    PUCHAR Ntdll64, MapView, SignalAndWait;
    HANDLE Mapped = NULL, Continue = NULL, RemoteMapped = NULL, RemoteContinue = NULL;
    HANDLE WaitObjects[2];
    UCHAR Hook[sizeof(MapViewHook)];
    UCHAR Jump[12] = { 0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0 }; /* mov rax, imm64 / jmp rax */
    PVOID RemoteHook = NULL;
    SIZE_T RegionSize = PAGE_SIZE;
    SIZE_T Written = 0;
    LARGE_INTEGER Timeout;
    NTSTATUS Status;
    BOOLEAN Hooked = FALSE;
    BOOLEAN Success = FALSE;

    Ntdll64 = FindNative64Ntdll();
    if (!Ntdll64)
        return FALSE;

    MapView = FindNative64Export(Ntdll64, "NtMapViewOfSection");
    SignalAndWait = FindNative64Export(Ntdll64, "NtSignalAndWaitForSingleObject");
    if (!IsNativeStub(MapView) || !IsNativeStub(SignalAndWait))
        return FALSE;

    if (!NT_SUCCESS(NtCreateEvent(&Mapped, EVENT_ALL_ACCESS, NULL, SynchronizationEvent, FALSE)) ||
        !NT_SUCCESS(NtCreateEvent(&Continue, EVENT_ALL_ACCESS, NULL, SynchronizationEvent, FALSE)) ||
        !NT_SUCCESS(NtDuplicateObject(NtCurrentProcess(), Mapped, ProcessHandle, &RemoteMapped,
                                      EVENT_MODIFY_STATE | SYNCHRONIZE, 0, 0)) ||
        !NT_SUCCESS(NtDuplicateObject(NtCurrentProcess(), Continue, ProcessHandle, &RemoteContinue,
                                      EVENT_MODIFY_STATE | SYNCHRONIZE, 0, 0)) ||
        !NT_SUCCESS(NtAllocateVirtualMemory(ProcessHandle, &RemoteHook, 0, &RegionSize,
                                            MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)))
    {
        goto Cleanup;
    }

    RtlCopyMemory(Hook, MapViewHook, sizeof(Hook));
    RtlCopyMemory(Hook + HOOK_MAP_SERVICE, MapView + 4, sizeof(ULONG));
    RtlCopyMemory(Hook + HOOK_WAIT_SERVICE, SignalAndWait + 4, sizeof(ULONG));
    RtlCopyMemory(Hook + HOOK_MAPPED_EVENT, &RemoteMapped, sizeof(ULONG));
    RtlCopyMemory(Hook + HOOK_CONTINUE_EVENT, &RemoteContinue, sizeof(ULONG));
    RtlCopyMemory(Jump + 2, &RemoteHook, sizeof(ULONG));

    if (!NT_SUCCESS(NtWriteVirtualMemory(ProcessHandle, RemoteHook, Hook, sizeof(Hook), &Written)))
        goto Cleanup;

    Hooked = WriteChildCode(ProcessHandle, MapView, Jump, sizeof(Jump));
    if (!Hooked || !NT_SUCCESS(NtResumeThread(ThreadHandle, NULL)))
        goto Cleanup;

    WaitObjects[0] = Mapped;
    WaitObjects[1] = ProcessHandle;
    Timeout.QuadPart = -10000LL * WOW64_CHILD_TIMEOUT_MS;

    for (;;)
    {
        Status = NtWaitForMultipleObjects(2, WaitObjects, WaitAny, FALSE, &Timeout);
        if (Status != STATUS_WAIT_0)
        {
            NtSuspendThread(ThreadHandle, NULL);
            break;
        }

        Success = IsMappedInChild(ProcessHandle, NtdllBase);
        if (Success)
        {
            NtSuspendThread(ThreadHandle, NULL);
            break;
        }
        NtSetEvent(Continue, NULL);
    }

Cleanup:
    if (Hooked)
        WriteChildCode(ProcessHandle, MapView, MapView, sizeof(Jump)); /* restore from our own copy */
    if (Continue)
        NtSetEvent(Continue, NULL);
    if (RemoteMapped)
        NtDuplicateObject(ProcessHandle, RemoteMapped, NULL, NULL, 0, 0, DUPLICATE_CLOSE_SOURCE);
    if (RemoteContinue)
        NtDuplicateObject(ProcessHandle, RemoteContinue, NULL, NULL, 0, 0, DUPLICATE_CLOSE_SOURCE);
    if (Mapped)
        NtClose(Mapped);
    if (Continue)
        NtClose(Continue);
    return Success;
}

static BOOLEAN
MapNtdllInSuspendedChild(HANDLE ProcessHandle, PVOID NtdllBase)
{
    HANDLE ThreadHandle;
    ULONG SuspendCount = 0;
    BOOLEAN Success = FALSE;

    if (!NT_SUCCESS(OpenInitialThread(ProcessHandle, &ThreadHandle)))
        return FALSE;

    if (NT_SUCCESS(NtSuspendThread(ThreadHandle, &SuspendCount)))
    {
        NtResumeThread(ThreadHandle, NULL);
        if (SuspendCount == 1)
            Success = RunUntilNtdllMapped(ProcessHandle, ThreadHandle, NtdllBase);
    }

    NtClose(ThreadHandle);
    return Success;
}

static BOOLEAN
IsOwnNtdllAddress(PVOID Address, PVOID *NtdllBase)
{
    static UNICODE_STRING NtdllName = RTL_CONSTANT_STRING(L"ntdll.dll");
    static PVOID Base = NULL;
    static ULONG Size = 0;
    PIMAGE_NT_HEADERS Nt;
    PVOID Module = NULL;

    if (Base == NULL)
    {
        if (!NT_SUCCESS(LdrGetDllHandle(NULL, NULL, &NtdllName, &Module)))
            return FALSE;
        Nt = RtlImageNtHeader(Module);
        if (!Nt)
            return FALSE;
        Size = Nt->OptionalHeader.SizeOfImage;
        InterlockedExchangePointer(&Base, Module);
    }

    *NtdllBase = Base;
    return (ULONG_PTR)Address - (ULONG_PTR)Base < Size;
}

#endif /* _M_IX86 */

NTSTATUS
NTAPI
NtReadVirtualMemoryInternal(
    IN HANDLE ProcessHandle,
    IN PVOID BaseAddress,
    OUT PVOID Buffer,
    IN SIZE_T NumberOfBytesToRead,
    OUT PSIZE_T NumberOfBytesRead OPTIONAL)
{
    NTSTATUS Status;
#if defined(_M_IX86)
    PVOID NtdllBase;
#endif

    Status = NtReadVirtualMemory(ProcessHandle, BaseAddress, Buffer, NumberOfBytesToRead, NumberOfBytesRead);

#if defined(_M_IX86)
    if (Status == STATUS_PARTIAL_COPY &&
        ProcessHandle != NtCurrentProcess() &&
        NtCurrentTeb()->WOW32Reserved != NULL &&
        IsOwnNtdllAddress(BaseAddress, &NtdllBase) &&
        !IsMappedInChild(ProcessHandle, NtdllBase) &&
        MapNtdllInSuspendedChild(ProcessHandle, NtdllBase))
    {
        Status = NtReadVirtualMemory(ProcessHandle, BaseAddress, Buffer, NumberOfBytesToRead, NumberOfBytesRead);
    }
#endif

    return Status;
}
