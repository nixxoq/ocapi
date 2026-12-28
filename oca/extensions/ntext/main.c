/*++

Copyright (c) 2018 Shorthorn Project

Module Name:

    main.c

Abstract:

    main file

Author:

    Skulltrail 17-March-2018

Revision History:

--*/

#include <main.h>

VOID NTAPI NtextHookAfdPoll(VOID);
VOID RtlpInitializeKeyedEvent(VOID);
VOID RtlpCloseKeyedEvent(VOID);
VOID NTAPI RtlpInitDeferredCriticalSection(VOID);
void load_global_options(void);
void init_locale();
void NTAPI RtlpInitSRWLock();
VOID InitializeGlobalKeyedEventHandle();
VOID NTAPI NtextInitTokenIntegrityTable(VOID);
VOID NTAPI NtextHookNtQueryInformationProcess(VOID);
// todo: remove this function when the hardcoded "--no-sandbox" value will be removed
VOID NTAPI NtextDisableKernel32NoSandbox(VOID);
VOID NTAPI NtextInitShadowVm(VOID);
BOOL IsUniprocessorMachine = FALSE;

#if defined(_M_IX86)

/* 32-bit TEB fields used under WOW64 */
#define TEB32_TEB64_POINTER     0xF70   /* GdiBatchCount: address of the 64-bit TEB */
#define TEB32_WOW_TEB_OFFSET    0xFDC   /* WowTebOffset, added in Windows 10 */

// Windows 10 stores the offset from the 32-bit TEB to the 64-bit one in TEB.WowTebOffset
static VOID
NtextInitWowTebOffset(VOID)
{
    PUCHAR Teb32 = (PUCHAR)NtCurrentTeb();
    ULONG Teb64;

    if (NtCurrentTeb()->WOW32Reserved == NULL)
        return;

    Teb64 = *(PULONG)(Teb32 + TEB32_TEB64_POINTER);
    if (Teb64 != 0 && Teb64 < (ULONG)Teb32 && *(PLONG)(Teb32 + TEB32_WOW_TEB_OFFSET) == 0)
        *(PLONG)(Teb32 + TEB32_WOW_TEB_OFFSET) = (LONG)(Teb64 - (ULONG)Teb32);
}

#endif

/*****************************************************
 *      DllMain
 */
BOOL 
WINAPI 
LdrInitialize(
	HANDLE hDll, 
	DWORD dwReason, 
	LPVOID reserved
)
{
#if defined(_M_IX86)
    if (dwReason == DLL_PROCESS_ATTACH || dwReason == DLL_THREAD_ATTACH)
        NtextInitWowTebOffset();
#endif

    if (dwReason == DLL_PROCESS_ATTACH)
    {
		RtlInitializeCriticalSection(&time_tz_section);
		RtlInitializeCriticalSection(&localeCritSection);
		RtlInitializeCriticalSection(&loader_section);
		NtextInitTokenIntegrityTable();
		NtextHookNtQueryInformationProcess();
		NtextDisableKernel32NoSandbox(); // todo: remove this function when the hardcoded "--no-sandbox" value will be removed
		NtextInitShadowVm();
		//RtlInitializeCriticalSection(&dlldir_section);
		load_global_options();		
		init_locale();
        // LdrDisableThreadCalloutsForDll(hDll);
        //RtlpInitializeKeyedEvent();
        RtlpInitDeferredCriticalSection();
		//RtlpInitSRWLock(NtCurrentTeb()->ProcessEnvironmentBlock);
		RtlpInitConditionVariable(NtCurrentTeb()->ProcessEnvironmentBlock);
		InitializeGlobalKeyedEventHandle();
		NtextHookAfdPoll();
		if (NtCurrentTeb()->ProcessEnvironmentBlock->NumberOfProcessors == 1)
		{
			IsUniprocessorMachine = TRUE;
		}
    }
    else if (dwReason == DLL_PROCESS_DETACH)
    {
       //RtlpCloseKeyedEvent();
    }	
	
    return TRUE;
}