/*++

Copyright (c) 2026 Shorthorn Project

Module Name:

    shadow_vm.c

Abstract:

    User-mode shadow MEM_RESERVE manager for x64 NT 5.2 (Windows Server 2003).

    NT 5.2 pre-charges 4 KB of Commit Charge per 2 MB of MEM_RESERVE (2 MB/GB)
    for worst-case page tables. Modern 64-bit allocators (Chromium PartitionAlloc,
    V8 cages, Steam/Electron) reserve 144-204 GB per process assuming Windows 8.1+
    zero-cost MEM_RESERVE, exhausting CommitLimit while physical RAM is free.

    This module hooks ntdll virtual memory syscalls in-process via trampolines
    (without modifying ntdll.dll on disk) and backs large (>= 256 MB) pure
    MEM_RESERVE regions lazily in 2 MB kernel sub-VADs on MEM_COMMIT, releasing
    empty 2 MB sub-VADs back to the kernel on MEM_DECOMMIT.

--*/

#include <main.h>

#if defined(_M_AMD64)

#ifndef MEM_RESET_UNDO
#define MEM_RESET_UNDO          0x01000000
#endif

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif

#ifndef STATUS_FREE_VM_NOT_AT_BASE
#define STATUS_FREE_VM_NOT_AT_BASE ((NTSTATUS)0xC000009FL)
#endif

#ifndef STATUS_NOT_COMMITTED
#define STATUS_NOT_COMMITTED ((NTSTATUS)0xC000002DL)
#endif

#define SHADOW_PAGE_SIZE            ((SIZE_T)0x1000)
#define SHADOW_ALLOC_GRAN           ((SIZE_T)0x10000)
#define SHADOW_CHUNK_SIZE           ((SIZE_T)0x200000)          /* 2 MB */
#define SHADOW_MIN_SIZE             ((SIZE_T)0x10000000)        /* 256 MB */
#define SHADOW_MAX_REGION_SIZE      ((SIZE_T)0x4000000000ULL)   /* 256 GB */
#define SHADOW_MAX_REGIONS          256

/* Dedicated 4 TB band for BaseAddress == NULL shadow reservations */
#define SHADOW_AUTO_BASE            ((ULONG_PTR)0x0000020000000000ULL)
#define SHADOW_AUTO_LIMIT           ((ULONG_PTR)0x0000060000000000ULL)
#define SHADOW_MIN_EXPLICIT_BASE    ((ULONG_PTR)0x0000000100000000ULL)
#define SHADOW_MAX_USER_VA          ((ULONG_PTR)0x000007FFFFFE0000ULL)

#define SHADOW_ALIGN_DOWN(v, a)     ((ULONG_PTR)(v) & ~((ULONG_PTR)(a) - 1))
#define SHADOW_ALIGN_UP(v, a)       (((ULONG_PTR)(v) + ((ULONG_PTR)(a) - 1)) & ~((ULONG_PTR)(a) - 1))

typedef NTSTATUS (NTAPI *PFN_NtAllocateVirtualMemory)(
    HANDLE ProcessHandle,
    PVOID *BaseAddress,
    ULONG_PTR ZeroBits,
    PSIZE_T RegionSize,
    ULONG AllocationType,
    ULONG Protect);

typedef NTSTATUS (NTAPI *PFN_NtFreeVirtualMemory)(
    HANDLE ProcessHandle,
    PVOID *BaseAddress,
    PSIZE_T RegionSize,
    ULONG FreeType);

typedef NTSTATUS (NTAPI *PFN_NtQueryVirtualMemory)(
    HANDLE ProcessHandle,
    PVOID BaseAddress,
    MEMORY_INFORMATION_CLASS MemoryInformationClass,
    PVOID MemoryInformation,
    SIZE_T MemoryInformationLength,
    PSIZE_T ReturnLength);

typedef NTSTATUS (NTAPI *PFN_NtProtectVirtualMemory)(
    HANDLE ProcessHandle,
    PVOID *BaseAddress,
    PSIZE_T RegionSize,
    ULONG NewProtect,
    PULONG OldProtect);

typedef NTSTATUS (NTAPI *PFN_NtMapViewOfSection)(
    HANDLE SectionHandle,
    HANDLE ProcessHandle,
    PVOID *BaseAddress,
    ULONG_PTR ZeroBits,
    SIZE_T CommitSize,
    PLARGE_INTEGER SectionOffset,
    PSIZE_T ViewSize,
    SECTION_INHERIT InheritDisposition,
    ULONG AllocationType,
    ULONG Win32Protect);

typedef struct _SHADOW_VM_REGION
{
    BOOLEAN   InUse;
    ULONG     AllocProtect;
    ULONG_PTR Base;
    SIZE_T    Size;          /* Page-aligned visible reservation size */
    SIZE_T    VaSize;        /* 64 KB-aligned virtual address span */
    SIZE_T    ChunkCount;
    PBYTE     BackedBitmap;
    SIZE_T    BitmapBytes;
} SHADOW_VM_REGION, *PSHADOW_VM_REGION;

static PFN_NtAllocateVirtualMemory g_pNtAllocateVirtualMemoryNative = NULL;
static PFN_NtFreeVirtualMemory     g_pNtFreeVirtualMemoryNative     = NULL;
static PFN_NtQueryVirtualMemory    g_pNtQueryVirtualMemoryNative    = NULL;
static PFN_NtProtectVirtualMemory  g_pNtProtectVirtualMemoryNative  = NULL;
static PFN_NtMapViewOfSection      g_pNtMapViewOfSectionNative      = NULL;

static RTL_CRITICAL_SECTION        g_ShadowVmLock;
static BOOLEAN                     g_ShadowVmInitialized = FALSE;
static volatile LONG               g_ShadowActiveCount   = 0;
static ULONG_PTR                   g_ShadowAutoCursor    = SHADOW_AUTO_BASE;
static SHADOW_VM_REGION            g_ShadowRegions[SHADOW_MAX_REGIONS];

static __inline BOOLEAN
ShadowBitmapGet(
    IN PSHADOW_VM_REGION Region,
    IN SIZE_T ChunkIndex)
{
    return (Region->BackedBitmap[ChunkIndex >> 3] & (1U << (ChunkIndex & 7))) != 0;
}

static __inline VOID
ShadowBitmapSet(
    IN PSHADOW_VM_REGION Region,
    IN SIZE_T ChunkIndex)
{
    Region->BackedBitmap[ChunkIndex >> 3] |= (BYTE)(1U << (ChunkIndex & 7));
}

static __inline VOID
ShadowBitmapClear(
    IN PSHADOW_VM_REGION Region,
    IN SIZE_T ChunkIndex)
{
    Region->BackedBitmap[ChunkIndex >> 3] &= (BYTE)~(1U << (ChunkIndex & 7));
}

static __inline ULONG_PTR
ShadowChunkStart(
    IN PSHADOW_VM_REGION Region,
    IN SIZE_T ChunkIndex)
{
    return Region->Base + (ChunkIndex * SHADOW_CHUNK_SIZE);
}

static __inline SIZE_T
ShadowChunkLength(
    IN PSHADOW_VM_REGION Region,
    IN SIZE_T ChunkIndex)
{
    ULONG_PTR Start = ShadowChunkStart(Region, ChunkIndex);
    ULONG_PTR End = Region->Base + Region->Size;
    SIZE_T Remaining = (SIZE_T)(End - Start);
    return (Remaining < SHADOW_CHUNK_SIZE) ? Remaining : SHADOW_CHUNK_SIZE;
}

static BOOLEAN
ShadowMightContainLockFree(
    IN ULONG_PTR Address)
{
    ULONG i;

    for (i = 0; i < SHADOW_MAX_REGIONS; i++)
    {
        if (g_ShadowRegions[i].InUse)
        {
            ULONG_PTR Base = g_ShadowRegions[i].Base;
            SIZE_T Size = g_ShadowRegions[i].Size;
            if (Address >= Base && Address < Base + Size)
                return TRUE;
        }
    }

    return FALSE;
}

static BOOLEAN
ShadowMightOverlapLockFree(
    IN ULONG_PTR Start,
    IN ULONG_PTR End)
{
    ULONG i;

    for (i = 0; i < SHADOW_MAX_REGIONS; i++)
    {
        if (g_ShadowRegions[i].InUse)
        {
            ULONG_PTR RStart = g_ShadowRegions[i].Base;
            ULONG_PTR REnd = RStart + g_ShadowRegions[i].VaSize;
            if (Start < REnd && End > RStart)
                return TRUE;
        }
    }

    return FALSE;
}

static BOOLEAN
ShadowTryAcquireLock(VOID)
{
    ULONG Spin;

    for (Spin = 0; Spin < 512; Spin++)
    {
        if (RtlTryEnterCriticalSection(&g_ShadowVmLock))
            return TRUE;
        YieldProcessor();
    }

    return FALSE;
}

static PSHADOW_VM_REGION
ShadowFindContainingLocked(
    IN ULONG_PTR Address)
{
    ULONG i;

    for (i = 0; i < SHADOW_MAX_REGIONS; i++)
    {
        if (g_ShadowRegions[i].InUse &&
            Address >= g_ShadowRegions[i].Base &&
            Address < g_ShadowRegions[i].Base + g_ShadowRegions[i].Size)
        {
            return &g_ShadowRegions[i];
        }
    }

    return NULL;
}

static PSHADOW_VM_REGION
ShadowFindOverlapLocked(
    IN ULONG_PTR Start,
    IN ULONG_PTR End)
{
    ULONG i;

    for (i = 0; i < SHADOW_MAX_REGIONS; i++)
    {
        ULONG_PTR RStart;
        ULONG_PTR REnd;

        if (!g_ShadowRegions[i].InUse)
            continue;

        RStart = g_ShadowRegions[i].Base;
        REnd = RStart + g_ShadowRegions[i].VaSize;
        if (Start < REnd && End > RStart)
            return &g_ShadowRegions[i];
    }

    return NULL;
}

static BOOLEAN
ShadowIsKernelRangeFree(
    IN ULONG_PTR Start,
    IN SIZE_T Length)
{
    MEMORY_BASIC_INFORMATION Mbi;
    SIZE_T RetLen = 0;
    NTSTATUS Status;

    if (Start < SHADOW_ALLOC_GRAN || Length == 0)
        return FALSE;
    if (Start + Length < Start || Start + Length > SHADOW_MAX_USER_VA)
        return FALSE;

    Status = g_pNtQueryVirtualMemoryNative(NtCurrentProcess(),
                                           (PVOID)Start,
                                           MemoryBasicInformation,
                                           &Mbi,
                                           sizeof(Mbi),
                                           &RetLen);
    if (!NT_SUCCESS(Status))
        return FALSE;

    if (Mbi.State != MEM_FREE)
        return FALSE;

    if ((ULONG_PTR)Mbi.BaseAddress > Start)
        return FALSE;

    if (((ULONG_PTR)Mbi.BaseAddress + Mbi.RegionSize) < (Start + Length))
        return FALSE;

    return TRUE;
}

static VOID
ShadowTryReleaseEmptyChunkLocked(
    IN PSHADOW_VM_REGION Region,
    IN SIZE_T ChunkIndex)
{
    ULONG_PTR ChunkBase;
    SIZE_T ChunkLen;
    MEMORY_BASIC_INFORMATION Mbi;
    SIZE_T RetLen = 0;
    NTSTATUS Status;

    if (!ShadowBitmapGet(Region, ChunkIndex))
        return;

    ChunkBase = ShadowChunkStart(Region, ChunkIndex);
    ChunkLen = ShadowChunkLength(Region, ChunkIndex);

    Status = g_pNtQueryVirtualMemoryNative(NtCurrentProcess(),
                                           (PVOID)ChunkBase,
                                           MemoryBasicInformation,
                                           &Mbi,
                                           sizeof(Mbi),
                                           &RetLen);
    if (NT_SUCCESS(Status) &&
        Mbi.State == MEM_RESERVE &&
        (ULONG_PTR)Mbi.BaseAddress == ChunkBase &&
        Mbi.RegionSize >= ChunkLen)
    {
        PVOID FreeBase = (PVOID)ChunkBase;
        SIZE_T FreeSize = 0;

        if (NT_SUCCESS(g_pNtFreeVirtualMemoryNative(NtCurrentProcess(),
                                                    &FreeBase,
                                                    &FreeSize,
                                                    MEM_RELEASE)))
        {
            ShadowBitmapClear(Region, ChunkIndex);
        }
    }
}

static VOID
ShadowReleaseAllChunksLocked(
    IN PSHADOW_VM_REGION Region)
{
    SIZE_T ByteIdx;
    SIZE_T TotalBytes = (Region->ChunkCount + 7) >> 3;

    for (ByteIdx = 0; ByteIdx < TotalBytes; ByteIdx++)
    {
        BYTE Bits = Region->BackedBitmap[ByteIdx];
        ULONG Bit;

        if (Bits == 0)
            continue;

        for (Bit = 0; Bit < 8; Bit++)
        {
            if (Bits & (1U << Bit))
            {
                SIZE_T ChunkIdx = (ByteIdx << 3) + Bit;
                if (ChunkIdx < Region->ChunkCount)
                {
                    PVOID FreeBase = (PVOID)ShadowChunkStart(Region, ChunkIdx);
                    SIZE_T FreeSize = 0;
                    g_pNtFreeVirtualMemoryNative(NtCurrentProcess(),
                                                 &FreeBase,
                                                 &FreeSize,
                                                 MEM_RELEASE);
                }
            }
        }
        Region->BackedBitmap[ByteIdx] = 0;
    }
}

static ULONG_PTR
ShadowPickAutoBaseLocked(
    IN SIZE_T VaSize)
{
    SIZE_T Align = SHADOW_CHUNK_SIZE;
    ULONG Pass;

    /* Naturally align large power-of-two requests up to 16 GB so PartitionAlloc
       aligned probes succeed without over-allocating 2x. */
    if ((VaSize & (VaSize - 1)) == 0)
    {
        if (VaSize <= ((SIZE_T)16ULL << 30))
            Align = VaSize;
        else
            Align = ((SIZE_T)16ULL << 30);
    }

    for (Pass = 0; Pass < 2; Pass++)
    {
        ULONG_PTR Cur = SHADOW_ALIGN_UP(g_ShadowAutoCursor, Align);
        ULONG Wrapped = 0;

        while (Wrapped < 2)
        {
            PSHADOW_VM_REGION Overlap;

            if (Cur < SHADOW_AUTO_BASE || Cur + VaSize > SHADOW_AUTO_LIMIT || Cur + VaSize < Cur)
            {
                Cur = SHADOW_ALIGN_UP(SHADOW_AUTO_BASE, Align);
                Wrapped++;
                if (Cur + VaSize > SHADOW_AUTO_LIMIT)
                    break;
                continue;
            }

            Overlap = ShadowFindOverlapLocked(Cur, Cur + VaSize);
            if (Overlap != NULL)
            {
                Cur = SHADOW_ALIGN_UP(Overlap->Base + Overlap->VaSize, Align);
                continue;
            }

            if (ShadowIsKernelRangeFree(Cur, VaSize))
            {
                g_ShadowAutoCursor = Cur + VaSize;
                if (g_ShadowAutoCursor >= SHADOW_AUTO_LIMIT)
                    g_ShadowAutoCursor = SHADOW_AUTO_BASE;
                return Cur;
            }

            Cur = SHADOW_ALIGN_UP(Cur + Align, Align);
        }

        /* Fallback to 2 MB alignment if strict power-of-two alignment had no slot */
        if (Align == SHADOW_CHUNK_SIZE)
            break;
        Align = SHADOW_CHUNK_SIZE;
    }

    return 0;
}

static NTSTATUS
ShadowRegisterRegionLocked(
    IN ULONG_PTR Base,
    IN SIZE_T VisibleSize,
    IN SIZE_T VaSize,
    IN ULONG AllocProtect)
{
    ULONG Slot;
    SIZE_T ChunkCount;
    SIZE_T BitmapSize;
    PVOID Bitmap = NULL;
    NTSTATUS Status;

    for (Slot = 0; Slot < SHADOW_MAX_REGIONS; Slot++)
    {
        if (!g_ShadowRegions[Slot].InUse)
            break;
    }

    if (Slot == SHADOW_MAX_REGIONS)
        return STATUS_INSUFFICIENT_RESOURCES;

    ChunkCount = (VisibleSize + SHADOW_CHUNK_SIZE - 1) / SHADOW_CHUNK_SIZE;
    BitmapSize = SHADOW_ALIGN_UP((ChunkCount + 7) >> 3, SHADOW_PAGE_SIZE);

    Status = g_pNtAllocateVirtualMemoryNative(NtCurrentProcess(),
                                              &Bitmap,
                                              0,
                                              &BitmapSize,
                                              MEM_COMMIT | MEM_RESERVE,
                                              PAGE_READWRITE);
    if (!NT_SUCCESS(Status) || !Bitmap)
        return Status;

    g_ShadowRegions[Slot].AllocProtect = AllocProtect;
    g_ShadowRegions[Slot].Base = Base;
    g_ShadowRegions[Slot].Size = VisibleSize;
    g_ShadowRegions[Slot].VaSize = VaSize;
    g_ShadowRegions[Slot].ChunkCount = ChunkCount;
    g_ShadowRegions[Slot].BackedBitmap = (PBYTE)Bitmap;
    g_ShadowRegions[Slot].BitmapBytes = BitmapSize;
    MemoryBarrier();
    g_ShadowRegions[Slot].InUse = TRUE;

    InterlockedIncrement(&g_ShadowActiveCount);
    return STATUS_SUCCESS;
}

static NTSTATUS
ShadowCommitRangeLocked(
    IN PSHADOW_VM_REGION Region,
    IN ULONG_PTR CommitStart,
    IN ULONG_PTR CommitEnd,
    IN ULONG AllocationType,
    IN ULONG Protect)
{
    SIZE_T FirstChunk;
    SIZE_T LastChunk;
    SIZE_T c;
    NTSTATUS Status = STATUS_SUCCESS;

    if (CommitStart < Region->Base || CommitEnd > Region->Base + Region->Size || CommitEnd <= CommitStart)
        return STATUS_CONFLICTING_ADDRESSES;

    FirstChunk = (CommitStart - Region->Base) / SHADOW_CHUNK_SIZE;
    LastChunk = (CommitEnd - 1 - Region->Base) / SHADOW_CHUNK_SIZE;

    /* Handle MEM_RESET / MEM_RESET_UNDO without backing new chunks */
    if ((AllocationType & (MEM_RESET | MEM_RESET_UNDO)) != 0 &&
        (AllocationType & MEM_COMMIT) == 0)
    {
        for (c = FirstChunk; c <= LastChunk; c++)
        {
            ULONG_PTR ChunkBase = ShadowChunkStart(Region, c);
            ULONG_PTR ChunkEnd = ChunkBase + ShadowChunkLength(Region, c);
            ULONG_PTR SubStart = (CommitStart > ChunkBase) ? CommitStart : ChunkBase;
            ULONG_PTR SubEnd = (CommitEnd < ChunkEnd) ? CommitEnd : ChunkEnd;
            PVOID NativeBase = (PVOID)SubStart;
            SIZE_T NativeSize = (SIZE_T)(SubEnd - SubStart);

            if (!ShadowBitmapGet(Region, c))
                return STATUS_NOT_COMMITTED;

            Status = g_pNtAllocateVirtualMemoryNative(NtCurrentProcess(),
                                                      &NativeBase,
                                                      0,
                                                      &NativeSize,
                                                      AllocationType,
                                                      Protect);
            if (!NT_SUCCESS(Status))
                return Status;
        }
        return STATUS_SUCCESS;
    }

    /* Phase 1: Ensure every touched 2 MB chunk is reserved in the kernel */
    for (c = FirstChunk; c <= LastChunk; c++)
    {
        if (!ShadowBitmapGet(Region, c))
        {
            PVOID ChunkBase = (PVOID)ShadowChunkStart(Region, c);
            SIZE_T ChunkLen = ShadowChunkLength(Region, c);

            Status = g_pNtAllocateVirtualMemoryNative(NtCurrentProcess(),
                                                      &ChunkBase,
                                                      0,
                                                      &ChunkLen,
                                                      MEM_RESERVE,
                                                      Region->AllocProtect);
            if (!NT_SUCCESS(Status))
            {
                SIZE_T Roll;
                for (Roll = FirstChunk; Roll < c; Roll++)
                    ShadowTryReleaseEmptyChunkLocked(Region, Roll);
                return Status;
            }
            ShadowBitmapSet(Region, c);
        }
    }

    /* Phase 2: Commit requested sub-slices chunk by chunk */
    for (c = FirstChunk; c <= LastChunk; c++)
    {
        ULONG_PTR ChunkBase = ShadowChunkStart(Region, c);
        ULONG_PTR ChunkEnd = ChunkBase + ShadowChunkLength(Region, c);
        ULONG_PTR SubStart = (CommitStart > ChunkBase) ? CommitStart : ChunkBase;
        ULONG_PTR SubEnd = (CommitEnd < ChunkEnd) ? CommitEnd : ChunkEnd;
        PVOID NativeBase = (PVOID)SubStart;
        SIZE_T NativeSize = (SIZE_T)(SubEnd - SubStart);

        Status = g_pNtAllocateVirtualMemoryNative(NtCurrentProcess(),
                                                  &NativeBase,
                                                  0,
                                                  &NativeSize,
                                                  MEM_COMMIT,
                                                  Protect);
        if (!NT_SUCCESS(Status))
        {
            SIZE_T Roll;
            for (Roll = FirstChunk; Roll <= LastChunk; Roll++)
                ShadowTryReleaseEmptyChunkLocked(Region, Roll);
            return Status;
        }
    }

    return STATUS_SUCCESS;
}

static ULONG_PTR
ShadowFindFreeKernelAddressLocked(
    IN ULONG_PTR Hint,
    IN SIZE_T NeededSize,
    IN ULONG AllocationType)
{
    ULONG_PTR Cursor = SHADOW_ALIGN_UP(Hint, SHADOW_ALLOC_GRAN);
    ULONG LimitCount = 0;

    while (Cursor + NeededSize <= SHADOW_MAX_USER_VA && Cursor + NeededSize > Cursor && LimitCount < 1024)
    {
        MEMORY_BASIC_INFORMATION Mbi;
        SIZE_T RetLen = 0;
        NTSTATUS Status;
        PSHADOW_VM_REGION Overlap;

        LimitCount++;

        Overlap = ShadowFindOverlapLocked(Cursor, Cursor + NeededSize);
        if (Overlap != NULL)
        {
            Cursor = SHADOW_ALIGN_UP(Overlap->Base + Overlap->VaSize, SHADOW_ALLOC_GRAN);
            continue;
        }

        Status = g_pNtQueryVirtualMemoryNative(NtCurrentProcess(),
                                               (PVOID)Cursor,
                                               MemoryBasicInformation,
                                               &Mbi,
                                               sizeof(Mbi),
                                               &RetLen);
        if (!NT_SUCCESS(Status))
            break;

        if (Mbi.State == MEM_FREE)
        {
            ULONG_PTR FreeEnd = (ULONG_PTR)Mbi.BaseAddress + Mbi.RegionSize;
            if (FreeEnd >= Cursor + NeededSize)
            {
                if (ShadowFindOverlapLocked(Cursor, Cursor + NeededSize) == NULL)
                    return Cursor;
            }
        }

        if ((ULONG_PTR)Mbi.BaseAddress + Mbi.RegionSize <= Cursor)
            break;

        Cursor = SHADOW_ALIGN_UP((ULONG_PTR)Mbi.BaseAddress + Mbi.RegionSize, SHADOW_ALLOC_GRAN);
    }

    UNREFERENCED_PARAMETER(AllocationType);
    return 0;
}

static NTSTATUS
NTAPI
HookNtAllocateVirtualMemory(
    IN HANDLE ProcessHandle,
    IN OUT PVOID *BaseAddress,
    IN ULONG_PTR ZeroBits,
    IN OUT PSIZE_T RegionSize,
    IN ULONG AllocationType,
    IN ULONG Protect)
{
    ULONG_PTR ReqBase;
    SIZE_T ReqSize;
    NTSTATUS Status;

    if (ProcessHandle != NtCurrentProcess() || !BaseAddress || !RegionSize)
    {
        return g_pNtAllocateVirtualMemoryNative(ProcessHandle,
                                                BaseAddress,
                                                ZeroBits,
                                                RegionSize,
                                                AllocationType,
                                                Protect);
    }

    ReqBase = (ULONG_PTR)*BaseAddress;
    ReqSize = *RegionSize;

    /* Fast path when no shadow regions exist and this cannot be a shadow reserve */
    if (g_ShadowActiveCount == 0 &&
        ((AllocationType & MEM_RESERVE) == 0 ||
         (AllocationType & MEM_COMMIT) != 0 ||
         Protect != PAGE_NOACCESS ||
         ReqSize < SHADOW_MIN_SIZE))
    {
        return g_pNtAllocateVirtualMemoryNative(ProcessHandle,
                                                BaseAddress,
                                                ZeroBits,
                                                RegionSize,
                                                AllocationType,
                                                Protect);
    }

    /* Case 1: MEM_COMMIT / MEM_RESET / MEM_RESET_UNDO on an existing shadow region */
    if (ReqBase != 0 &&
        (AllocationType & MEM_RESERVE) == 0 &&
        (AllocationType & (MEM_COMMIT | MEM_RESET | MEM_RESET_UNDO)) != 0 &&
        g_ShadowActiveCount > 0 &&
        ShadowMightContainLockFree(ReqBase))
    {
        PSHADOW_VM_REGION Region;

        RtlEnterCriticalSection(&g_ShadowVmLock);
        Region = ShadowFindContainingLocked(ReqBase);
        if (Region != NULL)
        {
            ULONG_PTR CommitStart;
            ULONG_PTR CommitEnd;

            if (ReqSize == 0)
            {
                RtlLeaveCriticalSection(&g_ShadowVmLock);
                return STATUS_INVALID_PARAMETER_4;
            }

            CommitStart = SHADOW_ALIGN_DOWN(ReqBase, SHADOW_PAGE_SIZE);
            CommitEnd = SHADOW_ALIGN_UP(ReqBase + ReqSize, SHADOW_PAGE_SIZE);
            if (CommitEnd < CommitStart)
            {
                RtlLeaveCriticalSection(&g_ShadowVmLock);
                return STATUS_INVALID_PARAMETER_4;
            }

            Status = ShadowCommitRangeLocked(Region, CommitStart, CommitEnd, AllocationType, Protect);
            RtlLeaveCriticalSection(&g_ShadowVmLock);

            if (NT_SUCCESS(Status))
            {
                *BaseAddress = (PVOID)CommitStart;
                *RegionSize = (SIZE_T)(CommitEnd - CommitStart);
            }
            return Status;
        }
        RtlLeaveCriticalSection(&g_ShadowVmLock);
    }

    /* Case 2: Pure MEM_RESERVE qualifying for shadow backing */
    if ((AllocationType & MEM_RESERVE) != 0 &&
        (AllocationType & MEM_COMMIT) == 0 &&
        (AllocationType & ~(MEM_RESERVE | MEM_TOP_DOWN)) == 0 &&
        ZeroBits == 0 &&
        Protect == PAGE_NOACCESS &&
        ReqSize >= SHADOW_MIN_SIZE &&
        ReqSize <= SHADOW_MAX_REGION_SIZE)
    {
        SIZE_T VisibleSize;
        SIZE_T VaSize;
        ULONG_PTR ChosenBase = 0;

        if (ReqBase != 0)
        {
            ULONG_PTR AlignedBase = SHADOW_ALIGN_DOWN(ReqBase, SHADOW_ALLOC_GRAN);
            ULONG_PTR VisibleEnd = SHADOW_ALIGN_UP(ReqBase + ReqSize, SHADOW_PAGE_SIZE);
            ULONG_PTR VaEnd = SHADOW_ALIGN_UP(VisibleEnd, SHADOW_ALLOC_GRAN);

            if (VisibleEnd < ReqBase || VaEnd < VisibleEnd)
                return STATUS_INVALID_PARAMETER_4;

            VisibleSize = (SIZE_T)(VisibleEnd - AlignedBase);
            VaSize = (SIZE_T)(VaEnd - AlignedBase);

            if (AlignedBase >= SHADOW_MIN_EXPLICIT_BASE && VaEnd <= SHADOW_MAX_USER_VA)
            {
                RtlEnterCriticalSection(&g_ShadowVmLock);
                if (ShadowFindOverlapLocked(AlignedBase, VaEnd) != NULL)
                {
                    RtlLeaveCriticalSection(&g_ShadowVmLock);
                    return STATUS_CONFLICTING_ADDRESSES;
                }

                if (!ShadowIsKernelRangeFree(AlignedBase, VaSize))
                {
                    RtlLeaveCriticalSection(&g_ShadowVmLock);
                    return STATUS_CONFLICTING_ADDRESSES;
                }

                Status = ShadowRegisterRegionLocked(AlignedBase, VisibleSize, VaSize, Protect);
                RtlLeaveCriticalSection(&g_ShadowVmLock);

                if (NT_SUCCESS(Status))
                {
                    *BaseAddress = (PVOID)AlignedBase;
                    *RegionSize = VisibleSize;
                    return STATUS_SUCCESS;
                }
                /* If shadow table is full, fall through to native kernel */
            }
        }
        else
        {
            VisibleSize = SHADOW_ALIGN_UP(ReqSize, SHADOW_PAGE_SIZE);
            VaSize = SHADOW_ALIGN_UP(VisibleSize, SHADOW_ALLOC_GRAN);

            RtlEnterCriticalSection(&g_ShadowVmLock);
            ChosenBase = ShadowPickAutoBaseLocked(VaSize);
            if (ChosenBase != 0)
            {
                Status = ShadowRegisterRegionLocked(ChosenBase, VisibleSize, VaSize, Protect);
                RtlLeaveCriticalSection(&g_ShadowVmLock);

                if (NT_SUCCESS(Status))
                {
                    *BaseAddress = (PVOID)ChosenBase;
                    *RegionSize = VisibleSize;
                    return STATUS_SUCCESS;
                }
            }
            else
            {
                RtlLeaveCriticalSection(&g_ShadowVmLock);
            }
        }
    }

    /* Case 3: Non-shadow explicit BaseAddress must not collide with shadow regions */
    if (ReqBase != 0 && (AllocationType & MEM_RESERVE) != 0 && g_ShadowActiveCount > 0)
    {
        ULONG_PTR AlignedBase = SHADOW_ALIGN_DOWN(ReqBase, SHADOW_ALLOC_GRAN);
        ULONG_PTR AlignedEnd = SHADOW_ALIGN_UP(ReqBase + ReqSize, SHADOW_ALLOC_GRAN);

        if (AlignedEnd > AlignedBase && ShadowMightOverlapLockFree(AlignedBase, AlignedEnd))
        {
            RtlEnterCriticalSection(&g_ShadowVmLock);
            if (ShadowFindOverlapLocked(AlignedBase, AlignedEnd) != NULL)
            {
                RtlLeaveCriticalSection(&g_ShadowVmLock);
                return STATUS_CONFLICTING_ADDRESSES;
            }
            RtlLeaveCriticalSection(&g_ShadowVmLock);
        }
    }

    /* Case 4: Native kernel allocation + lock-free post-check for BaseAddress == NULL collisions */
    Status = g_pNtAllocateVirtualMemoryNative(ProcessHandle,
                                              BaseAddress,
                                              ZeroBits,
                                              RegionSize,
                                              AllocationType,
                                              Protect);
    if (NT_SUCCESS(Status) && ReqBase == 0 && g_ShadowActiveCount > 0)
    {
        ULONG_PTR OutBase = (ULONG_PTR)*BaseAddress;
        SIZE_T OutSize = *RegionSize;
        SIZE_T OutVaSize = SHADOW_ALIGN_UP(OutSize, SHADOW_ALLOC_GRAN);

        if (ShadowMightOverlapLockFree(OutBase, OutBase + OutVaSize))
        {
            PSHADOW_VM_REGION Overlap;

            RtlEnterCriticalSection(&g_ShadowVmLock);
            Overlap = ShadowFindOverlapLocked(OutBase, OutBase + OutVaSize);
            if (Overlap != NULL)
            {
                PVOID FreeBase = (PVOID)OutBase;
                SIZE_T FreeSize = 0;
                ULONG_PTR AltBase;

                g_pNtFreeVirtualMemoryNative(NtCurrentProcess(), &FreeBase, &FreeSize, MEM_RELEASE);
                AltBase = ShadowFindFreeKernelAddressLocked(Overlap->Base + Overlap->VaSize,
                                                            OutVaSize,
                                                            AllocationType);
                if (AltBase != 0)
                {
                    PVOID RetryBase = (PVOID)AltBase;
                    SIZE_T RetrySize = ReqSize;
                    Status = g_pNtAllocateVirtualMemoryNative(ProcessHandle,
                                                              &RetryBase,
                                                              ZeroBits,
                                                              &RetrySize,
                                                              AllocationType,
                                                              Protect);
                    if (NT_SUCCESS(Status))
                    {
                        *BaseAddress = RetryBase;
                        *RegionSize = RetrySize;
                    }
                }
                else
                {
                    Status = STATUS_NO_MEMORY;
                }
            }
            RtlLeaveCriticalSection(&g_ShadowVmLock);
        }
    }

    return Status;
}

static NTSTATUS
NTAPI
HookNtFreeVirtualMemory(
    IN HANDLE ProcessHandle,
    IN OUT PVOID *BaseAddress,
    IN OUT PSIZE_T RegionSize,
    IN ULONG FreeType)
{
    ULONG_PTR ReqBase;
    SIZE_T ReqSize;
    PSHADOW_VM_REGION Region;

    if (ProcessHandle != NtCurrentProcess() || !BaseAddress || !RegionSize || g_ShadowActiveCount == 0)
    {
        return g_pNtFreeVirtualMemoryNative(ProcessHandle, BaseAddress, RegionSize, FreeType);
    }

    ReqBase = (ULONG_PTR)*BaseAddress;
    ReqSize = *RegionSize;

    if (!ShadowMightContainLockFree(ReqBase))
    {
        return g_pNtFreeVirtualMemoryNative(ProcessHandle, BaseAddress, RegionSize, FreeType);
    }

    RtlEnterCriticalSection(&g_ShadowVmLock);
    Region = ShadowFindContainingLocked(ReqBase);
    if (Region == NULL)
    {
        RtlLeaveCriticalSection(&g_ShadowVmLock);
        return g_pNtFreeVirtualMemoryNative(ProcessHandle, BaseAddress, RegionSize, FreeType);
    }

    if (FreeType == MEM_RELEASE)
    {
        ULONG_PTR RelStart = SHADOW_ALIGN_DOWN(ReqBase, SHADOW_PAGE_SIZE);
        ULONG_PTR RelEnd = (ReqSize == 0) ? (Region->Base + Region->Size) : SHADOW_ALIGN_UP(ReqBase + ReqSize, SHADOW_PAGE_SIZE);

        if (ReqSize == 0 && RelStart != Region->Base)
        {
            RtlLeaveCriticalSection(&g_ShadowVmLock);
            return STATUS_FREE_VM_NOT_AT_BASE;
        }

        if (RelStart == Region->Base && RelEnd >= Region->Base + Region->Size)
        {
            ULONG_PTR OldBase = Region->Base;
            SIZE_T OldSize = Region->Size;
            PVOID BmpBase = Region->BackedBitmap;
            SIZE_T BmpFreeSize = 0;

            Region->InUse = FALSE;
            MemoryBarrier();
            ShadowReleaseAllChunksLocked(Region);

            if (BmpBase != NULL)
            {
                g_pNtFreeVirtualMemoryNative(NtCurrentProcess(), &BmpBase, &BmpFreeSize, MEM_RELEASE);
            }

            RtlZeroMemory(Region, sizeof(*Region));
            InterlockedDecrement(&g_ShadowActiveCount);
            RtlLeaveCriticalSection(&g_ShadowVmLock);

            *BaseAddress = (PVOID)OldBase;
            *RegionSize = OldSize;
            return STATUS_SUCCESS;
        }

        /* Partial tail trim support (aligned to 64 KB) */
        if (RelEnd >= Region->Base + Region->Size &&
            (RelStart & (SHADOW_ALLOC_GRAN - 1)) == 0 &&
            RelStart > Region->Base &&
            RelStart < Region->Base + Region->Size)
        {
            SIZE_T FirstChunk = (RelStart - Region->Base) / SHADOW_CHUNK_SIZE;
            SIZE_T c;
            SIZE_T FreedBytes = (SIZE_T)((Region->Base + Region->Size) - RelStart);

            for (c = FirstChunk; c < Region->ChunkCount; c++)
            {
                if (!ShadowBitmapGet(Region, c))
                    continue;

                if (ShadowChunkStart(Region, c) >= RelStart)
                {
                    PVOID FreeBase = (PVOID)ShadowChunkStart(Region, c);
                    SIZE_T FreeSize = 0;
                    g_pNtFreeVirtualMemoryNative(NtCurrentProcess(), &FreeBase, &FreeSize, MEM_RELEASE);
                    ShadowBitmapClear(Region, c);
                }
                else
                {
                    ULONG_PTR ChunkEnd = ShadowChunkStart(Region, c) + ShadowChunkLength(Region, c);
                    PVOID DecBase = (PVOID)RelStart;
                    SIZE_T DecSize = (SIZE_T)(ChunkEnd - RelStart);
                    g_pNtFreeVirtualMemoryNative(NtCurrentProcess(), &DecBase, &DecSize, MEM_DECOMMIT);
                    ShadowTryReleaseEmptyChunkLocked(Region, c);
                }
            }

            Region->Size = (SIZE_T)(RelStart - Region->Base);
            Region->VaSize = SHADOW_ALIGN_UP(Region->Size, SHADOW_ALLOC_GRAN);
            Region->ChunkCount = (Region->Size + SHADOW_CHUNK_SIZE - 1) / SHADOW_CHUNK_SIZE;
            RtlLeaveCriticalSection(&g_ShadowVmLock);

            *BaseAddress = (PVOID)RelStart;
            *RegionSize = FreedBytes;
            return STATUS_SUCCESS;
        }

        RtlLeaveCriticalSection(&g_ShadowVmLock);
        return STATUS_UNABLE_TO_DELETE_SECTION;
    }

    if (FreeType == MEM_DECOMMIT)
    {
        ULONG_PTR DecStart = SHADOW_ALIGN_DOWN(ReqBase, SHADOW_PAGE_SIZE);
        ULONG_PTR DecEnd;
        SIZE_T FirstChunk;
        SIZE_T LastChunk;
        SIZE_T c;

        if (ReqSize == 0)
        {
            if (DecStart != Region->Base)
            {
                RtlLeaveCriticalSection(&g_ShadowVmLock);
                return STATUS_FREE_VM_NOT_AT_BASE;
            }

            DecEnd = Region->Base + Region->Size;
            ShadowReleaseAllChunksLocked(Region);
            RtlLeaveCriticalSection(&g_ShadowVmLock);

            *BaseAddress = (PVOID)DecStart;
            *RegionSize = (SIZE_T)(DecEnd - DecStart);
            return STATUS_SUCCESS;
        }

        DecEnd = SHADOW_ALIGN_UP(ReqBase + ReqSize, SHADOW_PAGE_SIZE);
        if (DecEnd < DecStart || DecEnd > Region->Base + Region->Size)
        {
            RtlLeaveCriticalSection(&g_ShadowVmLock);
            return STATUS_CONFLICTING_ADDRESSES;
        }

        FirstChunk = (DecStart - Region->Base) / SHADOW_CHUNK_SIZE;
        LastChunk = (DecEnd - 1 - Region->Base) / SHADOW_CHUNK_SIZE;

        for (c = FirstChunk; c <= LastChunk; c++)
        {
            ULONG_PTR ChunkBase;
            ULONG_PTR ChunkEnd;
            ULONG_PTR SubStart;
            ULONG_PTR SubEnd;
            PVOID NativeBase;
            SIZE_T NativeSize;

            if (!ShadowBitmapGet(Region, c))
                continue;

            ChunkBase = ShadowChunkStart(Region, c);
            ChunkEnd = ChunkBase + ShadowChunkLength(Region, c);
            SubStart = (DecStart > ChunkBase) ? DecStart : ChunkBase;
            SubEnd = (DecEnd < ChunkEnd) ? DecEnd : ChunkEnd;

            /* Fast path: full chunk decommit -> release sub-VAD directly */
            if (SubStart == ChunkBase && SubEnd == ChunkEnd)
            {
                PVOID FreeBase = (PVOID)ChunkBase;
                SIZE_T FreeSize = 0;
                if (NT_SUCCESS(g_pNtFreeVirtualMemoryNative(NtCurrentProcess(),
                                                            &FreeBase,
                                                            &FreeSize,
                                                            MEM_RELEASE)))
                {
                    ShadowBitmapClear(Region, c);
                    continue;
                }
            }

            NativeBase = (PVOID)SubStart;
            NativeSize = (SIZE_T)(SubEnd - SubStart);
            g_pNtFreeVirtualMemoryNative(NtCurrentProcess(),
                                         &NativeBase,
                                         &NativeSize,
                                         MEM_DECOMMIT);
            ShadowTryReleaseEmptyChunkLocked(Region, c);
        }

        RtlLeaveCriticalSection(&g_ShadowVmLock);
        *BaseAddress = (PVOID)DecStart;
        *RegionSize = (SIZE_T)(DecEnd - DecStart);
        return STATUS_SUCCESS;
    }

    RtlLeaveCriticalSection(&g_ShadowVmLock);
    return STATUS_INVALID_PARAMETER_4;
}

static NTSTATUS
NTAPI
HookNtProtectVirtualMemory(
    IN HANDLE ProcessHandle,
    IN OUT PVOID *BaseAddress,
    IN OUT PSIZE_T RegionSize,
    IN ULONG NewProtect,
    OUT PULONG OldProtect)
{
    ULONG_PTR ReqBase;
    SIZE_T ReqSize;
    PSHADOW_VM_REGION Region;
    ULONG_PTR ProtStart;
    ULONG_PTR ProtEnd;
    SIZE_T FirstChunk;
    SIZE_T LastChunk;
    SIZE_T c;
    ULONG FirstOldProtect = 0;
    NTSTATUS Status = STATUS_SUCCESS;

    if (ProcessHandle != NtCurrentProcess() ||
        !BaseAddress ||
        !RegionSize ||
        !OldProtect ||
        g_ShadowActiveCount == 0)
    {
        return g_pNtProtectVirtualMemoryNative(ProcessHandle,
                                               BaseAddress,
                                               RegionSize,
                                               NewProtect,
                                               OldProtect);
    }

    ReqBase = (ULONG_PTR)*BaseAddress;
    ReqSize = *RegionSize;

    if (!ShadowMightContainLockFree(ReqBase))
    {
        return g_pNtProtectVirtualMemoryNative(ProcessHandle,
                                               BaseAddress,
                                               RegionSize,
                                               NewProtect,
                                               OldProtect);
    }

    RtlEnterCriticalSection(&g_ShadowVmLock);
    Region = ShadowFindContainingLocked(ReqBase);
    if (Region == NULL)
    {
        RtlLeaveCriticalSection(&g_ShadowVmLock);
        return g_pNtProtectVirtualMemoryNative(ProcessHandle,
                                               BaseAddress,
                                               RegionSize,
                                               NewProtect,
                                               OldProtect);
    }

    if (ReqSize == 0)
    {
        RtlLeaveCriticalSection(&g_ShadowVmLock);
        return STATUS_INVALID_PARAMETER;
    }

    ProtStart = SHADOW_ALIGN_DOWN(ReqBase, SHADOW_PAGE_SIZE);
    ProtEnd = SHADOW_ALIGN_UP(ReqBase + ReqSize, SHADOW_PAGE_SIZE);
    if (ProtEnd < ProtStart || ProtEnd > Region->Base + Region->Size)
    {
        RtlLeaveCriticalSection(&g_ShadowVmLock);
        return STATUS_CONFLICTING_ADDRESSES;
    }

    FirstChunk = (ProtStart - Region->Base) / SHADOW_CHUNK_SIZE;
    LastChunk = (ProtEnd - 1 - Region->Base) / SHADOW_CHUNK_SIZE;

    for (c = FirstChunk; c <= LastChunk; c++)
    {
        if (!ShadowBitmapGet(Region, c))
        {
            RtlLeaveCriticalSection(&g_ShadowVmLock);
            return STATUS_NOT_COMMITTED;
        }
    }

    for (c = FirstChunk; c <= LastChunk; c++)
    {
        ULONG_PTR ChunkBase = ShadowChunkStart(Region, c);
        ULONG_PTR ChunkEnd = ChunkBase + ShadowChunkLength(Region, c);
        ULONG_PTR SubStart = (ProtStart > ChunkBase) ? ProtStart : ChunkBase;
        ULONG_PTR SubEnd = (ProtEnd < ChunkEnd) ? ProtEnd : ChunkEnd;
        PVOID NativeBase = (PVOID)SubStart;
        SIZE_T NativeSize = (SIZE_T)(SubEnd - SubStart);
        ULONG ChunkOldProtect = 0;

        Status = g_pNtProtectVirtualMemoryNative(NtCurrentProcess(),
                                                 &NativeBase,
                                                 &NativeSize,
                                                 NewProtect,
                                                 &ChunkOldProtect);
        if (!NT_SUCCESS(Status))
        {
            RtlLeaveCriticalSection(&g_ShadowVmLock);
            return Status;
        }

        if (c == FirstChunk)
            FirstOldProtect = ChunkOldProtect;
    }

    RtlLeaveCriticalSection(&g_ShadowVmLock);

    *BaseAddress = (PVOID)ProtStart;
    *RegionSize = (SIZE_T)(ProtEnd - ProtStart);
    *OldProtect = FirstOldProtect;
    return STATUS_SUCCESS;
}

static NTSTATUS
NTAPI
HookNtQueryVirtualMemory(
    IN HANDLE ProcessHandle,
    IN PVOID BaseAddress,
    IN MEMORY_INFORMATION_CLASS MemoryInformationClass,
    OUT PVOID MemoryInformation,
    IN SIZE_T MemoryInformationLength,
    OUT PSIZE_T ReturnLength OPTIONAL)
{
    ULONG_PTR QueryAddr;
    PSHADOW_VM_REGION Region;
    NTSTATUS Status;

    if (ProcessHandle != NtCurrentProcess() ||
        MemoryInformationClass != MemoryBasicInformation ||
        !MemoryInformation ||
        MemoryInformationLength < sizeof(MEMORY_BASIC_INFORMATION) ||
        g_ShadowActiveCount == 0)
    {
        return g_pNtQueryVirtualMemoryNative(ProcessHandle,
                                             BaseAddress,
                                             MemoryInformationClass,
                                             MemoryInformation,
                                             MemoryInformationLength,
                                             ReturnLength);
    }

    QueryAddr = SHADOW_ALIGN_DOWN((ULONG_PTR)BaseAddress, SHADOW_PAGE_SIZE);

    /* Never block indefinitely in NtQueryVirtualMemory: stack samplers (e.g.
       Chromium StackSamplingProfiler) suspend arbitrary threads that may hold
       g_ShadowVmLock and then call VirtualQuery to inspect stack/module bounds. */
    if (!ShadowTryAcquireLock())
    {
        ULONG i;

        Status = g_pNtQueryVirtualMemoryNative(ProcessHandle,
                                               BaseAddress,
                                               MemoryInformationClass,
                                               MemoryInformation,
                                               MemoryInformationLength,
                                               ReturnLength);
        if (NT_SUCCESS(Status))
        {
            PMEMORY_BASIC_INFORMATION OutMbi = (PMEMORY_BASIC_INFORMATION)MemoryInformation;

            for (i = 0; i < SHADOW_MAX_REGIONS; i++)
            {
                if (!g_ShadowRegions[i].InUse)
                    continue;
                if (QueryAddr >= g_ShadowRegions[i].Base &&
                    QueryAddr < g_ShadowRegions[i].Base + g_ShadowRegions[i].Size)
                {
                    if (OutMbi->State == MEM_FREE)
                    {
                        OutMbi->BaseAddress = (PVOID)QueryAddr;
                        OutMbi->AllocationBase = (PVOID)g_ShadowRegions[i].Base;
                        OutMbi->AllocationProtect = g_ShadowRegions[i].AllocProtect;
                        OutMbi->RegionSize = (SIZE_T)((g_ShadowRegions[i].Base + g_ShadowRegions[i].Size) - QueryAddr);
                        OutMbi->State = MEM_RESERVE;
                        OutMbi->Protect = 0;
                        OutMbi->Type = MEM_PRIVATE;
                    }
                    else
                    {
                        OutMbi->AllocationBase = (PVOID)g_ShadowRegions[i].Base;
                        OutMbi->AllocationProtect = g_ShadowRegions[i].AllocProtect;
                    }
                    return STATUS_SUCCESS;
                }
            }

            if (OutMbi->State == MEM_FREE)
            {
                ULONG_PTR FreeBase = (ULONG_PTR)OutMbi->BaseAddress;
                ULONG_PTR FreeEnd = FreeBase + OutMbi->RegionSize;
                ULONG_PTR MinShadowBase = FreeEnd;

                for (i = 0; i < SHADOW_MAX_REGIONS; i++)
                {
                    if (g_ShadowRegions[i].InUse &&
                        g_ShadowRegions[i].Base > FreeBase &&
                        g_ShadowRegions[i].Base < MinShadowBase)
                    {
                        MinShadowBase = g_ShadowRegions[i].Base;
                    }
                }

                if (MinShadowBase < FreeEnd)
                    OutMbi->RegionSize = (SIZE_T)(MinShadowBase - FreeBase);
            }
        }
        return Status;
    }

    Region = ShadowFindContainingLocked(QueryAddr);
    if (Region != NULL)
    {
        MEMORY_BASIC_INFORMATION Mbi;
        SIZE_T ChunkIdx = (QueryAddr - Region->Base) / SHADOW_CHUNK_SIZE;
        ULONG_PTR RegionEnd;
        SIZE_T NextIdx;

        RtlZeroMemory(&Mbi, sizeof(Mbi));

        if (!ShadowBitmapGet(Region, ChunkIdx))
        {
            Mbi.BaseAddress = (PVOID)QueryAddr;
            Mbi.AllocationBase = (PVOID)Region->Base;
            Mbi.AllocationProtect = Region->AllocProtect;
            Mbi.State = MEM_RESERVE;
            Mbi.Protect = 0;
            Mbi.Type = MEM_PRIVATE;
            RegionEnd = ShadowChunkStart(Region, ChunkIdx) + ShadowChunkLength(Region, ChunkIdx);
        }
        else
        {
            SIZE_T NativeRet = 0;
            Status = g_pNtQueryVirtualMemoryNative(NtCurrentProcess(),
                                                   (PVOID)QueryAddr,
                                                   MemoryBasicInformation,
                                                   &Mbi,
                                                   sizeof(Mbi),
                                                   &NativeRet);
            if (!NT_SUCCESS(Status))
            {
                RtlLeaveCriticalSection(&g_ShadowVmLock);
                return Status;
            }

            Mbi.AllocationBase = (PVOID)Region->Base;
            Mbi.AllocationProtect = Region->AllocProtect;
            RegionEnd = (ULONG_PTR)Mbi.BaseAddress + Mbi.RegionSize;
            if (RegionEnd > Region->Base + Region->Size)
                RegionEnd = Region->Base + Region->Size;
        }

        /* Coalesce contiguous chunks with matching state and protection */
        if (RegionEnd == ShadowChunkStart(Region, ChunkIdx) + ShadowChunkLength(Region, ChunkIdx))
        {
            for (NextIdx = ChunkIdx + 1; NextIdx < Region->ChunkCount; NextIdx++)
            {
                ULONG_PTR NextStart = ShadowChunkStart(Region, NextIdx);
                ULONG_PTR NextEnd = NextStart + ShadowChunkLength(Region, NextIdx);

                if (Mbi.State == MEM_RESERVE)
                {
                    if (!ShadowBitmapGet(Region, NextIdx))
                    {
                        RegionEnd = NextEnd;
                        continue;
                    }
                    else
                    {
                        MEMORY_BASIC_INFORMATION NextMbi;
                        SIZE_T NextRet = 0;
                        if (NT_SUCCESS(g_pNtQueryVirtualMemoryNative(NtCurrentProcess(),
                                                                     (PVOID)NextStart,
                                                                     MemoryBasicInformation,
                                                                     &NextMbi,
                                                                     sizeof(NextMbi),
                                                                     &NextRet)) &&
                            NextMbi.State == MEM_RESERVE)
                        {
                            ULONG_PTR Adv = NextStart + NextMbi.RegionSize;
                            if (Adv > NextEnd)
                                Adv = NextEnd;
                            RegionEnd = Adv;
                            if (RegionEnd == NextEnd)
                                continue;
                        }
                        break;
                    }
                }
                else if (Mbi.State == MEM_COMMIT)
                {
                    MEMORY_BASIC_INFORMATION NextMbi;
                    SIZE_T NextRet = 0;

                    if (!ShadowBitmapGet(Region, NextIdx))
                        break;

                    if (NT_SUCCESS(g_pNtQueryVirtualMemoryNative(NtCurrentProcess(),
                                                                 (PVOID)NextStart,
                                                                 MemoryBasicInformation,
                                                                 &NextMbi,
                                                                 sizeof(NextMbi),
                                                                 &NextRet)) &&
                        NextMbi.State == MEM_COMMIT &&
                        NextMbi.Protect == Mbi.Protect)
                    {
                        ULONG_PTR Adv = NextStart + NextMbi.RegionSize;
                        if (Adv > NextEnd)
                            Adv = NextEnd;
                        RegionEnd = Adv;
                        if (RegionEnd == NextEnd)
                            continue;
                    }
                    break;
                }
                else
                {
                    break;
                }
            }
        }

        Mbi.RegionSize = (SIZE_T)(RegionEnd - (ULONG_PTR)Mbi.BaseAddress);
        RtlLeaveCriticalSection(&g_ShadowVmLock);

        RtlCopyMemory(MemoryInformation, &Mbi, sizeof(Mbi));
        if (ReturnLength != NULL)
            *ReturnLength = sizeof(Mbi);
        return STATUS_SUCCESS;
    }

    /* Outside shadow regions: query native kernel and clamp MEM_FREE before next shadow region */
    Status = g_pNtQueryVirtualMemoryNative(ProcessHandle,
                                           BaseAddress,
                                           MemoryInformationClass,
                                           MemoryInformation,
                                           MemoryInformationLength,
                                           ReturnLength);
    if (NT_SUCCESS(Status))
    {
        PMEMORY_BASIC_INFORMATION OutMbi = (PMEMORY_BASIC_INFORMATION)MemoryInformation;
        if (OutMbi->State == MEM_FREE)
        {
            ULONG_PTR FreeBase = (ULONG_PTR)OutMbi->BaseAddress;
            ULONG_PTR FreeEnd = FreeBase + OutMbi->RegionSize;
            ULONG_PTR MinShadowBase = FreeEnd;
            ULONG i;

            for (i = 0; i < SHADOW_MAX_REGIONS; i++)
            {
                if (g_ShadowRegions[i].InUse &&
                    g_ShadowRegions[i].Base > FreeBase &&
                    g_ShadowRegions[i].Base < MinShadowBase)
                {
                    MinShadowBase = g_ShadowRegions[i].Base;
                }
            }

            if (MinShadowBase < FreeEnd)
            {
                OutMbi->RegionSize = (SIZE_T)(MinShadowBase - FreeBase);
            }
        }
    }

    RtlLeaveCriticalSection(&g_ShadowVmLock);
    return Status;
}

static NTSTATUS
NTAPI
HookNtMapViewOfSection(
    IN HANDLE SectionHandle,
    IN HANDLE ProcessHandle,
    IN OUT PVOID *BaseAddress,
    IN ULONG_PTR ZeroBits,
    IN SIZE_T CommitSize,
    IN OUT PLARGE_INTEGER SectionOffset OPTIONAL,
    IN OUT PSIZE_T ViewSize,
    IN SECTION_INHERIT InheritDisposition,
    IN ULONG AllocationType,
    IN ULONG Win32Protect)
{
    ULONG_PTR ReqBase;
    NTSTATUS Status;

    if (ProcessHandle != NtCurrentProcess() || !BaseAddress || !ViewSize || g_ShadowActiveCount == 0)
    {
        return g_pNtMapViewOfSectionNative(SectionHandle,
                                           ProcessHandle,
                                           BaseAddress,
                                           ZeroBits,
                                           CommitSize,
                                           SectionOffset,
                                           ViewSize,
                                           InheritDisposition,
                                           AllocationType,
                                           Win32Protect);
    }

    ReqBase = (ULONG_PTR)*BaseAddress;

    if (ReqBase != 0)
    {
        ULONG_PTR CheckStart = SHADOW_ALIGN_DOWN(ReqBase, SHADOW_ALLOC_GRAN);
        SIZE_T CheckLen = (*ViewSize != 0) ? SHADOW_ALIGN_UP(*ViewSize, SHADOW_ALLOC_GRAN) : SHADOW_ALLOC_GRAN;

        if (ShadowMightOverlapLockFree(CheckStart, CheckStart + CheckLen))
        {
            RtlEnterCriticalSection(&g_ShadowVmLock);
            if (ShadowFindOverlapLocked(CheckStart, CheckStart + CheckLen) != NULL)
            {
                RtlLeaveCriticalSection(&g_ShadowVmLock);
                return STATUS_CONFLICTING_ADDRESSES;
            }
            RtlLeaveCriticalSection(&g_ShadowVmLock);
        }
    }

    Status = g_pNtMapViewOfSectionNative(SectionHandle,
                                         ProcessHandle,
                                         BaseAddress,
                                         ZeroBits,
                                         CommitSize,
                                         SectionOffset,
                                         ViewSize,
                                         InheritDisposition,
                                         AllocationType,
                                         Win32Protect);

    if (NT_SUCCESS(Status) && ReqBase == 0)
    {
        ULONG_PTR OutBase = (ULONG_PTR)*BaseAddress;
        SIZE_T OutVaSize = SHADOW_ALIGN_UP(*ViewSize, SHADOW_ALLOC_GRAN);

        if (ShadowMightOverlapLockFree(OutBase, OutBase + OutVaSize))
        {
            PSHADOW_VM_REGION Overlap;

            RtlEnterCriticalSection(&g_ShadowVmLock);
            Overlap = ShadowFindOverlapLocked(OutBase, OutBase + OutVaSize);
            if (Overlap != NULL)
            {
                ULONG_PTR AltBase;

                NtUnmapViewOfSection(NtCurrentProcess(), (PVOID)OutBase);
                AltBase = ShadowFindFreeKernelAddressLocked(Overlap->Base + Overlap->VaSize,
                                                            OutVaSize,
                                                            AllocationType);
                if (AltBase != 0)
                {
                    PVOID RetryBase = (PVOID)AltBase;
                    SIZE_T RetryViewSize = *ViewSize;
                    Status = g_pNtMapViewOfSectionNative(SectionHandle,
                                                         ProcessHandle,
                                                         &RetryBase,
                                                         ZeroBits,
                                                         CommitSize,
                                                         SectionOffset,
                                                         &RetryViewSize,
                                                         InheritDisposition,
                                                         AllocationType,
                                                         Win32Protect);
                    if (NT_SUCCESS(Status))
                    {
                        *BaseAddress = RetryBase;
                        *ViewSize = RetryViewSize;
                    }
                }
                else
                {
                    Status = STATUS_CONFLICTING_ADDRESSES;
                }
            }
            RtlLeaveCriticalSection(&g_ShadowVmLock);
        }
    }

    return Status;
}

static BOOLEAN
IsExpectedX64SyscallStub(
    IN PBYTE Stub)
{
    return (Stub[0] == 0x4C && Stub[1] == 0x8B && Stub[2] == 0xD1 &&
            Stub[3] == 0xB8 && Stub[8] == 0x0F && Stub[9] == 0x05 && Stub[10] == 0xC3);
}

static VOID
PatchX64Stub(
    IN PBYTE Stub,
    IN PVOID Target)
{
    PVOID ProtectBase = Stub;
    SIZE_T ProtectSize = 16;
    ULONG OldProtect = 0;
    ULONG_PTR TargetAddr = (ULONG_PTR)Target;

    if (!NT_SUCCESS(g_pNtProtectVirtualMemoryNative(NtCurrentProcess(),
                                                    &ProtectBase,
                                                    &ProtectSize,
                                                    PAGE_EXECUTE_READWRITE,
                                                    &OldProtect)))
    {
        return;
    }

    Stub[0] = 0x48;
    Stub[1] = 0xB8;
    RtlCopyMemory(Stub + 2, &TargetAddr, sizeof(TargetAddr));
    Stub[10] = 0xFF;
    Stub[11] = 0xE0;

    NtFlushInstructionCache(NtCurrentProcess(), Stub, 16);
    g_pNtProtectVirtualMemoryNative(NtCurrentProcess(),
                                    &ProtectBase,
                                    &ProtectSize,
                                    OldProtect,
                                    &OldProtect);
}

VOID
NTAPI
NtextInitShadowVm(VOID)
{
    UNICODE_STRING NtDllName;
    PVOID NtDllBase = NULL;
    ANSI_STRING ProcName;
    PBYTE StubAlloc = NULL;
    PBYTE StubFree = NULL;
    PBYTE StubQuery = NULL;
    PBYTE StubProtect = NULL;
    PBYTE StubMap = NULL;
    BOOLEAN HookMap = FALSE;
    PVOID TrampolinePage = NULL;
    SIZE_T RegionSize = SHADOW_PAGE_SIZE;
    PVOID ProtectBase;
    SIZE_T ProtectSize;
    ULONG OldProtect = 0;
    NTSTATUS Status;

    if (g_ShadowVmInitialized)
        return;

    RtlInitUnicodeString(&NtDllName, L"ntdll.dll");
    if (!NT_SUCCESS(LdrGetDllHandle(NULL, NULL, &NtDllName, &NtDllBase)) || !NtDllBase)
        return;

    RtlInitAnsiString(&ProcName, "NtAllocateVirtualMemory");
    if (!NT_SUCCESS(LdrGetProcedureAddress(NtDllBase, &ProcName, 0, (PVOID *)&StubAlloc)) || !StubAlloc)
        return;
    RtlInitAnsiString(&ProcName, "NtFreeVirtualMemory");
    if (!NT_SUCCESS(LdrGetProcedureAddress(NtDllBase, &ProcName, 0, (PVOID *)&StubFree)) || !StubFree)
        return;
    RtlInitAnsiString(&ProcName, "NtQueryVirtualMemory");
    if (!NT_SUCCESS(LdrGetProcedureAddress(NtDllBase, &ProcName, 0, (PVOID *)&StubQuery)) || !StubQuery)
        return;
    RtlInitAnsiString(&ProcName, "NtProtectVirtualMemory");
    if (!NT_SUCCESS(LdrGetProcedureAddress(NtDllBase, &ProcName, 0, (PVOID *)&StubProtect)) || !StubProtect)
        return;
    RtlInitAnsiString(&ProcName, "NtMapViewOfSection");
    if (NT_SUCCESS(LdrGetProcedureAddress(NtDllBase, &ProcName, 0, (PVOID *)&StubMap)) &&
        StubMap &&
        IsExpectedX64SyscallStub(StubMap))
    {
        HookMap = TRUE;
    }

    /* Sandboxed child processes (Chromium/Opera/Steam) pre-hook NtMapViewOfSection
       before ntext!LdrInitialize runs, so only require clean stubs for the 4 core
       virtual memory syscalls and hook NtMapViewOfSection optionally. */
    if (!IsExpectedX64SyscallStub(StubAlloc) ||
        !IsExpectedX64SyscallStub(StubFree) ||
        !IsExpectedX64SyscallStub(StubQuery) ||
        !IsExpectedX64SyscallStub(StubProtect))
    {
        return;
    }

    Status = NtAllocateVirtualMemory(NtCurrentProcess(),
                                     &TrampolinePage,
                                     0,
                                     &RegionSize,
                                     MEM_COMMIT | MEM_RESERVE,
                                     PAGE_EXECUTE_READWRITE);
    if (!NT_SUCCESS(Status) || !TrampolinePage)
        return;

    RtlCopyMemory((PBYTE)TrampolinePage + 0x00, StubAlloc, 11);
    RtlCopyMemory((PBYTE)TrampolinePage + 0x10, StubFree, 11);
    RtlCopyMemory((PBYTE)TrampolinePage + 0x20, StubQuery, 11);
    RtlCopyMemory((PBYTE)TrampolinePage + 0x30, StubProtect, 11);
    if (HookMap)
        RtlCopyMemory((PBYTE)TrampolinePage + 0x40, StubMap, 11);
    NtFlushInstructionCache(NtCurrentProcess(), TrampolinePage, 0x50);

    ProtectBase = TrampolinePage;
    ProtectSize = RegionSize;
    NtProtectVirtualMemory(NtCurrentProcess(), &ProtectBase, &ProtectSize, PAGE_EXECUTE_READ, &OldProtect);

    g_pNtAllocateVirtualMemoryNative = (PFN_NtAllocateVirtualMemory)((PBYTE)TrampolinePage + 0x00);
    g_pNtFreeVirtualMemoryNative     = (PFN_NtFreeVirtualMemory)((PBYTE)TrampolinePage + 0x10);
    g_pNtQueryVirtualMemoryNative    = (PFN_NtQueryVirtualMemory)((PBYTE)TrampolinePage + 0x20);
    g_pNtProtectVirtualMemoryNative  = (PFN_NtProtectVirtualMemory)((PBYTE)TrampolinePage + 0x30);
    if (HookMap)
        g_pNtMapViewOfSectionNative  = (PFN_NtMapViewOfSection)((PBYTE)TrampolinePage + 0x40);

    RtlInitializeCriticalSection(&g_ShadowVmLock);
    g_ShadowVmInitialized = TRUE;

    PatchX64Stub(StubAlloc, (PVOID)HookNtAllocateVirtualMemory);
    PatchX64Stub(StubFree, (PVOID)HookNtFreeVirtualMemory);
    PatchX64Stub(StubQuery, (PVOID)HookNtQueryVirtualMemory);
    PatchX64Stub(StubProtect, (PVOID)HookNtProtectVirtualMemory);
    if (HookMap)
        PatchX64Stub(StubMap, (PVOID)HookNtMapViewOfSection);
}

#else

VOID
NTAPI
NtextInitShadowVm(VOID)
{
}

#endif
