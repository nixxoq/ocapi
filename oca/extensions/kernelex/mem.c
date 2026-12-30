/*++

Copyright (c) 2017 Shorthorn Project

Module Name:

    mem.c

Abstract:

    This module contains the Win32 Global Memory Management APIs

Author:

    Skulltrail 19-March-2017

Revision History:

--*/

#include "main.h"

#define DIV 1024

SIZE_T
WINAPI
GetLargePageMinimum (
    VOID
)
{
    return (SIZE_T) SharedUserData->LargePageMinimum;
}

BOOL 
WINAPI 
GetPhysicallyInstalledSystemMemory(
  _Out_  PULONGLONG TotalMemoryInKilobytes
)
{
	MEMORYSTATUSEX memory;
	memory.dwLength = sizeof(MEMORYSTATUSEX);
	GlobalMemoryStatusEx(&memory);
	*TotalMemoryInKilobytes = memory.ullTotalPhys/DIV;
	return TRUE;
}

// BOOL 
// WINAPI 
// AllocateUserPhysicalPagesNuma(
	// HANDLE hProcess, 
	// PULONG_PTR NumberOfPages, 
	// PULONG_PTR PageArray, 
	// DWORD nndPreferred
// )
// {
  // DWORD_PTR ThreadAffinitiyMask;
  // NTSTATUS Status; 
  // HANDLE CurrentThread; 
  // ULONGLONG ProcessorMask; 
  
  // DbgPrint("AllocateUserPhysicalPagesNuma called\n");

  // ThreadAffinitiyMask = 0;
  // if ( nndPreferred != -1 )
  // {
    // if ( !GetNumaNodeProcessorMask(nndPreferred, &ProcessorMask) )
      // return AllocateUserPhysicalPages(hProcess, NumberOfPages, PageArray);
    // ThreadAffinitiyMask = ProcessorMask;
    // CurrentThread = GetCurrentThread();
    // ThreadAffinitiyMask = SetThreadAffinityMask(CurrentThread, ThreadAffinitiyMask);
    // if ( !ThreadAffinitiyMask )
      // return FALSE;
  // }
  // Status = NtAllocateUserPhysicalPages(hProcess, NumberOfPages, PageArray);
  // if ( ThreadAffinitiyMask )
  // {
    // CurrentThread = GetCurrentThread();
    // SetThreadAffinityMask(CurrentThread, ThreadAffinitiyMask);
  // }
  // if ( NT_SUCCESS(Status) )
    // return TRUE;
  // BaseSetLastNTError(Status);
  // return FALSE;
// }

BOOL 
WINAPI 
AllocateUserPhysicalPagesNuma(
    HANDLE hProcess, 
    PULONG_PTR NumberOfPages, 
    PULONG_PTR PageArray, 
    DWORD nndPreferred
)
{
  DWORD_PTR AffinityMask = 0;
  NTSTATUS Status; 
  ULONGLONG ProcessorMask; 

  if (nndPreferred != NUMA_NO_PREFERRED_NODE)
  {
    DbgPrint("AllocateUserPhysicalPagesNuma called on NUMA node %i\n", nndPreferred);
    if (!GetNumaNodeProcessorMask(nndPreferred, &ProcessorMask))
        return AllocateUserPhysicalPages(hProcess, NumberOfPages, PageArray);
    
    AffinityMask = SetThreadAffinityMask(GetCurrentThread(), ProcessorMask);
    if (!AffinityMask)
      return FALSE;
  }
  
  Status = NtAllocateUserPhysicalPages(hProcess, NumberOfPages, PageArray);
  
  if (AffinityMask)
    SetThreadAffinityMask(GetCurrentThread(), AffinityMask);
  
  if (NT_SUCCESS(Status))
    return TRUE;
  
  BaseSetLastNTError(Status);
  return FALSE;
}

LPVOID 
WINAPI 
VirtualAllocExNuma(
	HANDLE ProcessHandle, 
	LPVOID BaseAddress, 
	SIZE_T AllocationSize, 
	DWORD AllocationType, 
	DWORD Protect, 
	DWORD nndPreferred
)
{
	if ( nndPreferred != -1 )
      AllocationType |= nndPreferred + 1;
    return VirtualAllocEx(ProcessHandle,
						  BaseAddress,
						  AllocationSize,
						  AllocationType,
						  Protect);
}

/***********************************************************************
 *             PrefetchVirtualMemory   (kernelex.@)
 */
BOOL 
WINAPI 
DECLSPEC_HOTPATCH 
PrefetchVirtualMemory( 
	HANDLE _hProcess, 
	ULONG_PTR _uNumberOfEntries,
    WIN32_MEMORY_RANGE_ENTRY *_pVirtualAddresses, 
	ULONG _fFlags 
)
{
	UNREFERENCED_PARAMETER(_hProcess);
	UNREFERENCED_PARAMETER(_uNumberOfEntries);
	UNREFERENCED_PARAMETER(_pVirtualAddresses);
	UNREFERENCED_PARAMETER(_fFlags);

	// 假装自己预取成功
	return TRUE;
}

// /***********************************************************************
 // *             DiscardVirtualMemory   (kernelex.@)
 // */
// DWORD WINAPI DECLSPEC_HOTPATCH DiscardVirtualMemory( void *addr, SIZE_T size )
// {
    // NTSTATUS status;
    // LPVOID ret = addr;

    // status = NtAllocateVirtualMemory( GetCurrentProcess(), &ret, 0, &size, MEM_RESET, PAGE_NOACCESS );
    // return RtlNtStatusToDosError( status );
// }

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif

typedef struct _OCA_MEM_ADDRESS_REQUIREMENTS
{
    PVOID  LowestStartingAddress;
    PVOID  HighestEndingAddress;
    SIZE_T Alignment;
} OCA_MEM_ADDRESS_REQUIREMENTS, *POCA_MEM_ADDRESS_REQUIREMENTS;

static VOID
EvictWorkingSetRange(
    _In_ PVOID Address,
    _In_ SIZE_T Size
)
{
    const SIZE_T Step = 0x200000; /* 2 MB slices stay within single sub-VADs */
    PBYTE Cursor = (PBYTE)Address;
    SIZE_T Remaining = Size;

    while (Remaining > 0)
    {
        SIZE_T Chunk = (Remaining > Step) ? Step : Remaining;
        VirtualUnlock(Cursor, Chunk);
        Cursor += Chunk;
        Remaining -= Chunk;
    }
}

DWORD
WINAPI
OfferVirtualMemory(
	_Inout_updates_(_uSize) PVOID _pVirtualAddress,
	_In_ SIZE_T _uSize,
	_In_ OFFER_PRIORITY _ePriority
)
{
	MEMORY_BASIC_INFORMATION _Info;

	if (!_pVirtualAddress || !_uSize)
		return ERROR_INVALID_PARAMETER;

	if (((ULONG_PTR)_pVirtualAddress & 0xFFF) || (_uSize & 0xFFF))
		return ERROR_INVALID_PARAMETER;

	if (_ePriority < VMOfferPriorityVeryLow || _ePriority >= VMOfferPriorityMaximum)
		return ERROR_INVALID_PARAMETER;

	if (VirtualQuery(_pVirtualAddress, &_Info, sizeof(_Info)) == 0)
		return GetLastError();

	if (_Info.State != MEM_COMMIT)
		return ERROR_INVALID_PARAMETER;

	if ((PBYTE)_pVirtualAddress + _uSize > (PBYTE)_Info.BaseAddress + _Info.RegionSize)
		return ERROR_INVALID_PARAMETER;

	/* Trim pages from Working Set to standby without discarding contents,
	   so ReclaimVirtualMemory can safely report ERROR_SUCCESS. */
	EvictWorkingSetRange(_pVirtualAddress, _uSize);
	return ERROR_SUCCESS;
}

DWORD
WINAPI
ReclaimVirtualMemory(
	_In_reads_(_uSize) void const* _pVirtualAddress,
	_In_ SIZE_T _uSize
)
{
	MEMORY_BASIC_INFORMATION _Info;

	if (!_pVirtualAddress || !_uSize)
		return ERROR_INVALID_PARAMETER;

	if (((ULONG_PTR)_pVirtualAddress & 0xFFF) || (_uSize & 0xFFF))
		return ERROR_INVALID_PARAMETER;

	if (VirtualQuery(_pVirtualAddress, &_Info, sizeof(_Info)) == 0)
		return GetLastError();

	if (_Info.State != MEM_COMMIT)
		return ERROR_INVALID_PARAMETER;

	if ((const BYTE*)_pVirtualAddress + _uSize > (const BYTE*)_Info.BaseAddress + _Info.RegionSize)
		return ERROR_INVALID_PARAMETER;

	return ERROR_SUCCESS;
}

DWORD
WINAPI
DiscardVirtualMemory(
    _Inout_updates_(_uSize) PVOID _pVirtualAddress,
    _In_ SIZE_T _uSize
)
{
    if (!_pVirtualAddress || !_uSize)
        return ERROR_INVALID_PARAMETER;

    if (((ULONG_PTR)_pVirtualAddress & 0xFFF) || (_uSize & 0xFFF))
        return ERROR_INVALID_PARAMETER;

    /* MEM_RESET marks pages discardable without altering protection or decommitting;
       VirtualUnlock immediately evicts them from the process Working Set. */
    if (!VirtualAlloc(_pVirtualAddress, _uSize, MEM_RESET, PAGE_READWRITE))
        return GetLastError();

    EvictWorkingSetRange(_pVirtualAddress, _uSize);
    return ERROR_SUCCESS;
}

PVOID
WINAPI
VirtualAlloc2(
        _In_opt_ HANDLE Process,
        _In_opt_ PVOID BaseAddress,
        _In_ SIZE_T Size,
        _In_ ULONG AllocationType,
        _In_ ULONG PageProtection,
        _Inout_updates_opt_(ParameterCount) MEM_EXTENDED_PARAMETER* ExtendedParameters,
        _In_ ULONG ParameterCount
        )
{
        ULONG i;
        BOOL HasNumaNode = FALSE;
        DWORD NumaNode = NUMA_NO_PREFERRED_NODE;
        POCA_MEM_ADDRESS_REQUIREMENTS AddrReq = NULL;
        HANDLE TargetProcess = Process ? Process : GetCurrentProcess();

        if (AllocationType & MEM_RESERVE_PLACEHOLDER)
        {
            SetLastError(ERROR_INVALID_PARAMETER);
            return NULL;
        }

        if (ExtendedParameters && ParameterCount)
        {
            for (i = 0; i < ParameterCount; ++i)
            {
                if (ExtendedParameters[i].Type == MemExtendedParameterNumaNode)
                {
                    HasNumaNode = TRUE;
                    NumaNode = ExtendedParameters[i].ULong;
                }
                else if (ExtendedParameters[i].Type == MemExtendedParameterAddressRequirements)
                {
                    AddrReq = (POCA_MEM_ADDRESS_REQUIREMENTS)ExtendedParameters[i].Pointer;
                }
            }
        }

        if (AddrReq != NULL && BaseAddress == NULL && Size > 0)
        {
            SYSTEM_INFO SysInfo;
            ULONG_PTR MinAddr;
            ULONG_PTR MaxAddr;
            SIZE_T Align;
            ULONG_PTR Cursor;
            ULONG Attempts = 0;

            GetSystemInfo(&SysInfo);
            MinAddr = (ULONG_PTR)SysInfo.lpMinimumApplicationAddress;
            MaxAddr = (ULONG_PTR)SysInfo.lpMaximumApplicationAddress;

            if (AddrReq->LowestStartingAddress)
            {
                if ((ULONG_PTR)AddrReq->LowestStartingAddress > MinAddr)
                    MinAddr = (ULONG_PTR)AddrReq->LowestStartingAddress;
            }
            if (AddrReq->HighestEndingAddress)
            {
                if ((ULONG_PTR)AddrReq->HighestEndingAddress < MaxAddr)
                    MaxAddr = (ULONG_PTR)AddrReq->HighestEndingAddress;
            }

            Align = AddrReq->Alignment ? AddrReq->Alignment : SysInfo.dwAllocationGranularity;
            if (Align < SysInfo.dwAllocationGranularity || (Align & (Align - 1)) != 0)
            {
                SetLastError(ERROR_INVALID_PARAMETER);
                return NULL;
            }

            Cursor = (MinAddr + Align - 1) & ~(Align - 1);
            while (Cursor >= MinAddr && Cursor + Size > Cursor && Cursor + Size - 1 <= MaxAddr && Attempts < 1024)
            {
                MEMORY_BASIC_INFORMATION Mbi;
                Attempts++;

                if (VirtualQueryEx(TargetProcess, (LPCVOID)Cursor, &Mbi, sizeof(Mbi)) == 0)
                    break;

                if (Mbi.State == MEM_FREE &&
                    ((ULONG_PTR)Mbi.BaseAddress + Mbi.RegionSize) >= Cursor + Size)
                {
                    PVOID Result = HasNumaNode
                        ? VirtualAllocExNuma(TargetProcess, (LPVOID)Cursor, Size, AllocationType, PageProtection, NumaNode)
                        : VirtualAllocEx(TargetProcess, (LPVOID)Cursor, Size, AllocationType, PageProtection);
                    if (Result != NULL)
                        return Result;
                }

                if ((ULONG_PTR)Mbi.BaseAddress + Mbi.RegionSize <= Cursor)
                    break;

                Cursor = (((ULONG_PTR)Mbi.BaseAddress + Mbi.RegionSize) + Align - 1) & ~(Align - 1);
            }

            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return NULL;
        }

        if (HasNumaNode)
            return VirtualAllocExNuma(TargetProcess, BaseAddress, Size, AllocationType, PageProtection, NumaNode);

        return VirtualAllocEx(TargetProcess, BaseAddress, Size, AllocationType, PageProtection);
}

BOOL
WINAPI
WriteProcessMemoryInternal(
    _In_ HANDLE hProcess,
    _In_ LPVOID lpBaseAddress,
    _In_ LPCVOID lpBuffer,
    _In_ SIZE_T nSize,
    _Out_opt_ SIZE_T *lpNumberOfBytesWritten)
{
    PVOID Base = lpBaseAddress;
    SIZE_T RegionSize = nSize;
    SIZE_T Written = 0;
    ULONG Protect, Dummy;
    NTSTATUS Status;

    Status = NtProtectVirtualMemory(hProcess, &Base, &RegionSize, PAGE_EXECUTE_READWRITE, &Protect);
    if (!NT_SUCCESS(Status))
    {
        Base = lpBaseAddress;
        RegionSize = nSize;
        Status = NtProtectVirtualMemory(hProcess, &Base, &RegionSize, PAGE_READWRITE, &Protect);
        if (!NT_SUCCESS(Status))
        {
            BaseSetLastNTError(Status);
            return FALSE;
        }
    }

    if (Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))
    {
        NtProtectVirtualMemory(hProcess, &Base, &RegionSize, Protect, &Dummy);
        Status = NtWriteVirtualMemory(hProcess, lpBaseAddress, (PVOID)lpBuffer, nSize, &Written);
    }
    else if (Protect & (PAGE_NOACCESS | PAGE_READONLY))
    {
        NtProtectVirtualMemory(hProcess, &Base, &RegionSize, Protect, &Dummy);
        BaseSetLastNTError(STATUS_ACCESS_VIOLATION);
        return FALSE;
    }
    else
    {
        Status = NtWriteVirtualMemory(hProcess, lpBaseAddress, (PVOID)lpBuffer, nSize, &Written);
        NtProtectVirtualMemory(hProcess, &Base, &RegionSize, Protect, &Dummy);
        if (!NT_SUCCESS(Status))
            Status = STATUS_ACCESS_VIOLATION;
    }

    if (lpNumberOfBytesWritten)
        *lpNumberOfBytesWritten = Written;

    if (!NT_SUCCESS(Status))
    {
        BaseSetLastNTError(Status);
        return FALSE;
    }

    NtFlushInstructionCache(hProcess, lpBaseAddress, nSize);
    return TRUE;
}
