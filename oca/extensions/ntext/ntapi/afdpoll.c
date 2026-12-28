/*++

Copyright (c) 2026 Shorthorn Project

Module Name:

    afdpoll.c

Abstract:

    Socket polls (IOCTL_AFD_POLL) of modern event loops on NT 5.x.

    NT 5.x can only cancel all requests that the calling thread issued on a
    file. Event loops such as mio (Rust), wepoll and libuv poll many sockets
    through one AFD handle and cancel single polls from any thread, so with
    NtCancelIoFile they either lose the polls of other sockets or cancel
    nothing and wait forever.

    AFD has its own way to cancel one poll: an exclusive poll completes the
    previous exclusive poll of the same socket. It completes with
    STATUS_SUCCESS and no handles, which these event loops treat as "no events,
    poll again". So submit their polls as exclusive ones, remember which socket
    belongs to which IO_STATUS_BLOCK, and cancel with another exclusive poll.

--*/

#include <main.h>

#define IOCTL_AFD_POLL          0x00012024
#define AFD_POLL_ALL            0x000001FF

/* FILE_INFORMATION_CLASS, its data is one ULONG with the flags */
#define OCA_FileIoCompletionNotificationInformation 41
#define OCA_FILE_SKIP_SET_EVENT_ON_HANDLE           0x2

#define AFD_POLL_BUCKETS        256
#define AFD_POLL_PRUNE_START    1024

typedef struct _OCA_AFD_POLL_INFO
{
    LARGE_INTEGER Timeout;
    ULONG NumberOfHandles;
    ULONG Exclusive;
    HANDLE Handle;
    ULONG PollEvents;
    NTSTATUS Status;
} OCA_AFD_POLL_INFO;

typedef struct _AFD_POLL_ENTRY
{
    struct _AFD_POLL_ENTRY *Next;
    PIO_STATUS_BLOCK IoStatusBlock;
    HANDLE Socket;
} AFD_POLL_ENTRY, *PAFD_POLL_ENTRY;

typedef NTSTATUS (NTAPI *PFN_NtDeviceIoControlFile)(
    HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK,
    ULONG, PVOID, ULONG, PVOID, ULONG);

typedef NTSTATUS (NTAPI *PFN_NtSetInformationFile)(
    HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);

static PFN_NtDeviceIoControlFile NativeDeviceIoControlFile = NULL;
static PFN_NtSetInformationFile NativeSetInformationFile = NULL;
static RTL_CRITICAL_SECTION AfdPollLock;
static PAFD_POLL_ENTRY AfdPollTable[AFD_POLL_BUCKETS];
static ULONG AfdPollCount = 0;
static ULONG AfdPollPruneAt = AFD_POLL_PRUNE_START;
static HANDLE AfdHelperHandle = NULL;

static __inline ULONG
AfdPollBucket(PIO_STATUS_BLOCK IoStatusBlock)
{
    ULONG_PTR Value = (ULONG_PTR)IoStatusBlock;
    return (ULONG)((Value >> 4) ^ (Value >> 12)) % AFD_POLL_BUCKETS;
}

/* The owner may have freed the block after the poll completed */
static BOOLEAN
AfdPollIsPending(PIO_STATUS_BLOCK IoStatusBlock)
{
    IO_STATUS_BLOCK Copy;
    SIZE_T Read = 0;

    return NT_SUCCESS(NtReadVirtualMemory(NtCurrentProcess(), IoStatusBlock, &Copy, sizeof(Copy), &Read)) &&
           Read == sizeof(Copy) && Copy.Status == STATUS_PENDING;
}

/* Called with the lock held */
static VOID
AfdPollPrune(VOID)
{
    PAFD_POLL_ENTRY *Link, Entry;
    ULONG i;

    for (i = 0; i < AFD_POLL_BUCKETS; i++)
    {
        Link = &AfdPollTable[i];
        while ((Entry = *Link) != NULL)
        {
            if (AfdPollIsPending(Entry->IoStatusBlock))
            {
                Link = &Entry->Next;
                continue;
            }
            *Link = Entry->Next;
            RtlFreeHeap(RtlGetProcessHeap(), 0, Entry);
            AfdPollCount--;
        }
    }

    AfdPollPruneAt = max(AFD_POLL_PRUNE_START, AfdPollCount * 2);
}

static VOID
AfdPollForget(PIO_STATUS_BLOCK IoStatusBlock)
{
    PAFD_POLL_ENTRY *Link, Entry;

    RtlEnterCriticalSection(&AfdPollLock);
    for (Link = &AfdPollTable[AfdPollBucket(IoStatusBlock)]; (Entry = *Link) != NULL; Link = &Entry->Next)
    {
        if (Entry->IoStatusBlock == IoStatusBlock)
        {
            *Link = Entry->Next;
            RtlFreeHeap(RtlGetProcessHeap(), 0, Entry);
            AfdPollCount--;
            break;
        }
    }
    RtlLeaveCriticalSection(&AfdPollLock);
}

/*
 * Returns FALSE if the poll must not be exclusive: when two event loops watch
 * the same socket, exclusive polls would keep completing each other.
 */
static BOOLEAN
AfdPollRemember(PIO_STATUS_BLOCK IoStatusBlock, HANDLE Socket)
{
    PAFD_POLL_ENTRY Entry, Found = NULL;
    BOOLEAN Result = TRUE;
    ULONG i;

    RtlEnterCriticalSection(&AfdPollLock);

    if (AfdPollCount >= AfdPollPruneAt)
        AfdPollPrune();

    for (i = 0; i < AFD_POLL_BUCKETS && Result; i++)
    {
        for (Entry = AfdPollTable[i]; Entry != NULL; Entry = Entry->Next)
        {
            if (Entry->IoStatusBlock == IoStatusBlock)
                Found = Entry;
            else if (Entry->Socket == Socket && AfdPollIsPending(Entry->IoStatusBlock))
            {
                Result = FALSE;
                break;
            }
        }
    }

    if (Result && Found == NULL)
    {
        Found = RtlAllocateHeap(RtlGetProcessHeap(), 0, sizeof(*Found));
        if (Found != NULL)
        {
            i = AfdPollBucket(IoStatusBlock);
            Found->IoStatusBlock = IoStatusBlock;
            Found->Next = AfdPollTable[i];
            AfdPollTable[i] = Found;
            AfdPollCount++;
        }
        else
        {
            Result = FALSE;
        }
    }

    if (Result)
        Found->Socket = Socket;

    RtlLeaveCriticalSection(&AfdPollLock);

    if (!Result)
        AfdPollForget(IoStatusBlock);

    return Result;
}

static NTSTATUS
NTAPI
NtDeviceIoControlFileHook(
    HANDLE FileHandle,
    HANDLE Event,
    PIO_APC_ROUTINE ApcRoutine,
    PVOID ApcContext,
    PIO_STATUS_BLOCK IoStatusBlock,
    ULONG IoControlCode,
    PVOID InputBuffer,
    ULONG InputBufferLength,
    PVOID OutputBuffer,
    ULONG OutputBufferLength)
{
    OCA_AFD_POLL_INFO PollInfo;
    NTSTATUS Status;

    /* Only single socket polls that complete through a completion port */
    if (IoControlCode == IOCTL_AFD_POLL &&
        Event == NULL && ApcRoutine == NULL && ApcContext != NULL &&
        IoStatusBlock != NULL && InputBuffer != NULL &&
        InputBufferLength == sizeof(PollInfo) &&
        ((OCA_AFD_POLL_INFO *)InputBuffer)->NumberOfHandles == 1 &&
        !((OCA_AFD_POLL_INFO *)InputBuffer)->Exclusive)
    {
        PollInfo = *(OCA_AFD_POLL_INFO *)InputBuffer;
        IoStatusBlock->Status = STATUS_PENDING;

        if (AfdPollRemember(IoStatusBlock, PollInfo.Handle))
        {
            PollInfo.Exclusive = TRUE;
            Status = NativeDeviceIoControlFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock,
                                               IoControlCode, &PollInfo, sizeof(PollInfo),
                                               OutputBuffer, OutputBufferLength);
            if (NT_ERROR(Status))
                AfdPollForget(IoStatusBlock);
            return Status;
        }
    }

    return NativeDeviceIoControlFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock,
                                     IoControlCode, InputBuffer, InputBufferLength,
                                     OutputBuffer, OutputBufferLength);
}

static HANDLE
AfdGetHelperHandle(VOID)
{
    UNICODE_STRING Name = RTL_CONSTANT_STRING(L"\\Device\\Afd\\Oca");
    OBJECT_ATTRIBUTES ObjectAttributes;
    IO_STATUS_BLOCK IoStatusBlock;
    HANDLE Handle;

    if (AfdHelperHandle != NULL)
        return AfdHelperHandle;

    InitializeObjectAttributes(&ObjectAttributes, &Name, 0, NULL, NULL);
    if (!NT_SUCCESS(NtCreateFile(&Handle, SYNCHRONIZE, &ObjectAttributes, &IoStatusBlock, NULL, 0,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN, 0, NULL, 0)))
        return NULL;

    if (InterlockedCompareExchangePointer(&AfdHelperHandle, Handle, NULL) != NULL)
        NtClose(Handle);

    return AfdHelperHandle;
}

/*
 * Returns FALSE if the request is not a poll submitted by the hook above, then
 * the caller has to cancel it in another way.
 */
BOOLEAN
NTAPI
NtextCancelAfdPoll(
    PIO_STATUS_BLOCK Request,
    PNTSTATUS Result)
{
    OCA_AFD_POLL_INFO PollInfo;
    IO_STATUS_BLOCK IoStatusBlock, CancelStatus;
    PAFD_POLL_ENTRY Entry;
    HANDLE Socket = NULL, Helper, Event;
    BOOLEAN Found = FALSE;
    NTSTATUS Status;

    if (NativeDeviceIoControlFile == NULL)
        return FALSE;

    RtlEnterCriticalSection(&AfdPollLock);
    for (Entry = AfdPollTable[AfdPollBucket(Request)]; Entry != NULL; Entry = Entry->Next)
    {
        if (Entry->IoStatusBlock == Request)
        {
            Socket = Entry->Socket;
            Found = TRUE;
            break;
        }
    }
    RtlLeaveCriticalSection(&AfdPollLock);

    if (!Found)
        return FALSE;

    if (Request->Status != STATUS_PENDING)
    {
        *Result = STATUS_NOT_FOUND;
        return TRUE;
    }

    Helper = AfdGetHelperHandle();
    if (Helper == NULL)
        return FALSE;

    Status = NtCreateEvent(&Event, EVENT_ALL_ACCESS, NULL, NotificationEvent, FALSE);
    if (!NT_SUCCESS(Status))
    {
        *Result = Status;
        return TRUE;
    }

    /* AFD rejects other timeouts for exclusive polls */
    PollInfo.Timeout.QuadPart = MAXLONGLONG;
    PollInfo.NumberOfHandles = 1;
    PollInfo.Exclusive = TRUE;
    PollInfo.Handle = Socket;
    PollInfo.PollEvents = AFD_POLL_ALL;
    PollInfo.Status = STATUS_SUCCESS;

    Status = NativeDeviceIoControlFile(Helper, Event, NULL, NULL, &IoStatusBlock, IOCTL_AFD_POLL,
                                       &PollInfo, sizeof(PollInfo), &PollInfo, sizeof(PollInfo));
    if (Status == STATUS_PENDING)
    {
        /* The old poll is already completed. This thread has no other request on the helper */
        NtCancelIoFile(Helper, &CancelStatus);
        NtWaitForSingleObject(Event, FALSE, NULL);
        Status = STATUS_SUCCESS;
    }
    NtClose(Event);

    *Result = NT_SUCCESS(Status) ? STATUS_SUCCESS : STATUS_NOT_FOUND;
    return TRUE;
}

/*
 * mio opens its AFD handle with SYNCHRONIZE access only and then asks the kernel
 * not to signal the file object. 2003 wants write access for that, later systems
 * want none, and WOW64 does not know the request at all. It is only an
 * optimization, so ignore the failure.
 */
static NTSTATUS
NTAPI
NtSetInformationFileHook(
    HANDLE FileHandle,
    PIO_STATUS_BLOCK IoStatusBlock,
    PVOID FileInformation,
    ULONG Length,
    FILE_INFORMATION_CLASS FileInformationClass)
{
    NTSTATUS Status;

    Status = NativeSetInformationFile(FileHandle, IoStatusBlock, FileInformation, Length, FileInformationClass);

    if ((Status == STATUS_ACCESS_DENIED || Status == STATUS_NOT_IMPLEMENTED ||
         Status == STATUS_INVALID_DEVICE_REQUEST || Status == STATUS_INVALID_INFO_CLASS ||
         Status == STATUS_NOT_SUPPORTED) &&
        (ULONG)FileInformationClass == OCA_FileIoCompletionNotificationInformation &&
        Length == sizeof(ULONG) &&
        *(PULONG)FileInformation == OCA_FILE_SKIP_SET_EVENT_ON_HANDLE)
    {
        IoStatusBlock->Status = STATUS_SUCCESS;
        IoStatusBlock->Information = 0;
        Status = STATUS_SUCCESS;
    }

    return Status;
}

/* Returns the size of a system call stub in ntdll, or 0 if it is unknown or already hooked */
static SIZE_T
AfdGetStubSize(PUCHAR Stub, UCHAR ArgumentBytes)
{
#if defined(_M_AMD64)
    /* mov r10, rcx / mov eax, id / syscall / ret */
    if (Stub[0] == 0x4C && Stub[1] == 0x8B && Stub[2] == 0xD1 && Stub[3] == 0xB8 &&
        Stub[8] == 0x0F && Stub[9] == 0x05 && Stub[10] == 0xC3)
        return 11;
#elif defined(_M_IX86)
    SIZE_T Size = 0;

    if (Stub[0] != 0xB8)
        return 0;

    /* WOW64: mov eax, id / (xor ecx, ecx | mov ecx, n) / lea edx, [esp+4] / call fs:[C0h] / ret n */
    if (Stub[5] == 0x33 && Stub[6] == 0xC9)
        Size = 7;
    else if (Stub[5] == 0xB9)
        Size = 10;
    if (Size != 0 && Stub[Size] == 0x8D && Stub[Size + 4] == 0x64 && Stub[Size + 5] == 0xFF)
        Size += 11;
    /* mov eax, id / mov edx, address / call (edx | [edx]) / ret n */
    else if (Stub[5] == 0xBA && Stub[10] == 0xFF && (Stub[11] == 0xD2 || Stub[11] == 0x12))
        Size = 12;
    else
        return 0;

    if (Stub[Size] == 0xC2 && Stub[Size + 1] == ArgumentBytes && Stub[Size + 2] == 0)
        return Size + 3;
#endif
    return 0;
}

/* Copies the stub to Trampoline and lets the original jump to Hook */
static BOOLEAN
AfdHookStub(PVOID NtDllBase, PSTR Name, UCHAR ArgumentBytes, PVOID Hook, PUCHAR Trampoline, PVOID *Native)
{
    ANSI_STRING ProcName;
    PVOID ProtectBase;
    SIZE_T ProtectSize, StubSize;
    ULONG OldProtect;
    PUCHAR Stub;

    RtlInitAnsiString(&ProcName, Name);
    if (!NT_SUCCESS(LdrGetProcedureAddress(NtDllBase, &ProcName, 0, (PVOID *)&Stub)))
        return FALSE;

    StubSize = AfdGetStubSize(Stub, ArgumentBytes);
    if (StubSize == 0)
        return FALSE;

    ProtectBase = Stub;
    ProtectSize = 16;
    if (!NT_SUCCESS(NtProtectVirtualMemory(NtCurrentProcess(), &ProtectBase, &ProtectSize,
                                           PAGE_EXECUTE_READWRITE, &OldProtect)))
        return FALSE;

    RtlCopyMemory(Trampoline, Stub, StubSize);
    *Native = Trampoline;

#if defined(_M_AMD64)
    {
        /* mov rax, imm64 / jmp rax: 12 bytes, the stubs are 16 bytes apart */
        ULONG_PTR Target = (ULONG_PTR)Hook;
        Stub[0] = 0x48;
        Stub[1] = 0xB8;
        RtlCopyMemory(Stub + 2, &Target, sizeof(Target));
        Stub[10] = 0xFF;
        Stub[11] = 0xE0;
    }
#elif defined(_M_IX86)
    {
        LONG Rel = (LONG)((ULONG_PTR)Hook - ((ULONG_PTR)Stub + 5));
        Stub[0] = 0xE9;
        RtlCopyMemory(Stub + 1, &Rel, sizeof(Rel));
    }
#endif

    NtProtectVirtualMemory(NtCurrentProcess(), &ProtectBase, &ProtectSize, OldProtect, &OldProtect);
    NtFlushInstructionCache(NtCurrentProcess(), Stub, 16);
    return TRUE;
}

VOID
NTAPI
NtextHookAfdPoll(VOID)
{
    static UNICODE_STRING NtDllName = RTL_CONSTANT_STRING(L"ntdll.dll");
    PVOID NtDllBase = NULL, Trampoline = NULL, ProtectBase;
    SIZE_T RegionSize = PAGE_SIZE, ProtectSize;
    ULONG OldProtect;

    /* Vista and later need none of this */
    if (SharedUserData->NtMajorVersion >= 6)
        return;

    if (!NT_SUCCESS(LdrGetDllHandle(NULL, NULL, &NtDllName, &NtDllBase)) ||
        !NT_SUCCESS(RtlInitializeCriticalSection(&AfdPollLock)) ||
        !NT_SUCCESS(NtAllocateVirtualMemory(NtCurrentProcess(), &Trampoline, 0, &RegionSize,
                                            MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)))
        return;

    AfdHookStub(NtDllBase, "NtDeviceIoControlFile", 10 * 4, NtDeviceIoControlFileHook,
                Trampoline, (PVOID *)&NativeDeviceIoControlFile);
    AfdHookStub(NtDllBase, "NtSetInformationFile", 5 * 4, NtSetInformationFileHook,
                (PUCHAR)Trampoline + 32, (PVOID *)&NativeSetInformationFile);

    ProtectBase = Trampoline;
    ProtectSize = RegionSize;
    NtProtectVirtualMemory(NtCurrentProcess(), &ProtectBase, &ProtectSize, PAGE_EXECUTE_READ, &OldProtect);
    NtFlushInstructionCache(NtCurrentProcess(), Trampoline, 64);
}
