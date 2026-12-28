/*++

Copyright (c) 2026 Shorthorn Project

Module Name:

    wow64_syscall.c

Abstract:

    NtSetInformationFile(FileIoCompletionNotificationInformation) for 32-bit
    processes on NT 5.2 x64.

    The kernel supports this class, but the thunk in wow64.dll does not know it
    and fails with STATUS_NOT_IMPLEMENTED, so SetFileCompletionNotificationModes
    fails and libuv (Node.js) cannot open any socket. Issue the system call from
    64-bit mode instead, without going through wow64.dll.

    ntext.spec exports NtSetInformationFileInternal under the native name.
    kernel32 imports it from ntext.

--*/

#include <main.h>

NTSTATUS
NTAPI
NtSetInformationFileInternal(
    IN HANDLE FileHandle,
    OUT PIO_STATUS_BLOCK IoStatusBlock,
    IN PVOID FileInformation,
    IN ULONG Length,
    IN FILE_INFORMATION_CLASS FileInformationClass);

#if defined(_M_IX86)

/* FileIoCompletionNotificationInformation, added in 2003 SP2 */
#define FILE_IO_COMPLETION_NOTIFICATION_CLASS 41

typedef struct _NATIVE_IO_STATUS_BLOCK64
{
    ULONGLONG Status;
    ULONGLONG Information;
} NATIVE_IO_STATUS_BLOCK64;

static __declspec(naked) NTSTATUS __cdecl
NativeSetInformationFile(
    ULONG ServiceNumber,                /* ebp+08h */
    HANDLE FileHandle,                  /* ebp+0Ch */
    NATIVE_IO_STATUS_BLOCK64 *IoStatus, /* ebp+10h */
    PVOID FileInformation,              /* ebp+14h */
    ULONG Length,                       /* ebp+18h */
    ULONG FileInformationClass)         /* ebp+1Ch */
{
#define B __asm _emit
    __asm
    {
        push ebp
        mov ebp, esp
        push ebx
        push esi
        push edi
        and esp, 0FFFFFFF0h
        sub esp, 40h

        /* push 33h / call $+5 / add dword ptr [esp], 5 / retf */
        B 0x6A B 0x33
        B 0xE8 B 0 B 0 B 0 B 0
        B 0x83 B 0x04 B 0x24 B 0x05
        B 0xCB

        /* 64-bit code */
        B 0x4C B 0x63 B 0x55 B 0x0C             /* movsxd r10, dword ptr [rbp+0Ch] */
        B 0x8B B 0x55 B 0x10                    /* mov edx, [rbp+10h] */
        B 0x44 B 0x8B B 0x45 B 0x14             /* mov r8d, [rbp+14h] */
        B 0x44 B 0x8B B 0x4D B 0x18             /* mov r9d, [rbp+18h] */
        B 0x8B B 0x45 B 0x1C                    /* mov eax, [rbp+1Ch] */
        B 0x48 B 0x89 B 0x44 B 0x24 B 0x28      /* mov [rsp+28h], rax */
        B 0x8B B 0x45 B 0x08                    /* mov eax, [rbp+8] */
        B 0x0F B 0x05                           /* syscall */

        /* call $+5 / mov dword ptr [rsp+4], 23h / add dword ptr [rsp], 0Dh / retf */
        B 0xE8 B 0 B 0 B 0 B 0
        B 0xC7 B 0x44 B 0x24 B 0x04 B 0x23 B 0 B 0 B 0
        B 0x83 B 0x04 B 0x24 B 0x0D
        B 0xCB

        /* 32-bit code. AMD leaves SS unusable after sysret until it is reloaded */
        mov cx, ds
        mov ss, cx
        lea esp, [ebp-0Ch]
        pop edi
        pop esi
        pop ebx
        pop ebp
        ret
    }
#undef B
}

#endif /* _M_IX86 */

NTSTATUS
NTAPI
NtSetInformationFileInternal(
    IN HANDLE FileHandle,
    OUT PIO_STATUS_BLOCK IoStatusBlock,
    IN PVOID FileInformation,
    IN ULONG Length,
    IN FILE_INFORMATION_CLASS FileInformationClass)
{
    NTSTATUS Status;

    Status = NtSetInformationFile(FileHandle, IoStatusBlock, FileInformation, Length, FileInformationClass);

#if defined(_M_IX86)
    if (Status == STATUS_NOT_IMPLEMENTED &&
        (ULONG)FileInformationClass == FILE_IO_COMPLETION_NOTIFICATION_CLASS &&
        NtCurrentTeb()->WOW32Reserved != NULL)
    {
        /* NT 5.2 uses the same service numbers in both ntdlls: mov eax, id */
        const UCHAR *Stub = (const UCHAR *)NtSetInformationFile;
        NATIVE_IO_STATUS_BLOCK64 IoStatus64 = { 0 };

        /* Our import may be a jump through the import table */
        if (Stub[0] == 0xFF && Stub[1] == 0x25)
            Stub = **(const UCHAR ***)(Stub + 2);

        if (Stub[0] == 0xB8 && *(const ULONG UNALIGNED *)(Stub + 1) < 0x1000)
        {
            Status = NativeSetInformationFile(*(const ULONG UNALIGNED *)(Stub + 1), FileHandle, &IoStatus64,
                                              FileInformation, Length, (ULONG)FileInformationClass);
            if (NT_SUCCESS(Status))
            {
                IoStatusBlock->Status = (NTSTATUS)IoStatus64.Status;
                IoStatusBlock->Information = (ULONG_PTR)IoStatus64.Information;
            }
        }
    }
#endif

    return Status;
}
