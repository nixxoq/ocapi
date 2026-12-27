/*++

Copyright (c) 2017 Shorthorn Project

Module Name:

    fileinfo.c

Abstract:

    This module implements Win32 File Information for others functions APIs

Author:

    Skulltrail 25-March-2017

Revision History:

--*/

#include "main.h"

WINE_DEFAULT_DEBUG_CHANNEL(fileinfo);

BOOL bIsFileApiAnsi = TRUE; // set the file api to ansi or oem

static BOOL (WINAPI *pSetFileCompletionNotificationModes)(HANDLE, UCHAR);

PWCHAR
FilenameA2W(
	LPCSTR NameA, 
	BOOL alloc
)
{
   ANSI_STRING str;
   UNICODE_STRING strW;
   PUNICODE_STRING pstrW;
   NTSTATUS Status;

   ASSERT(NtCurrentTeb()->StaticUnicodeString.MaximumLength == sizeof(NtCurrentTeb()->StaticUnicodeBuffer));

   RtlInitAnsiString(&str, NameA);
   pstrW = alloc ? &strW : &NtCurrentTeb()->StaticUnicodeString;

   if (bIsFileApiAnsi)
        Status= RtlAnsiStringToUnicodeString( pstrW, &str, (BOOLEAN)alloc );
   else
        Status= RtlOemStringToUnicodeString( pstrW, &str, (BOOLEAN)alloc );

    if (NT_SUCCESS(Status))
       return pstrW->Buffer;

    if (Status== STATUS_BUFFER_OVERFLOW)
        SetLastError( ERROR_FILENAME_EXCED_RANGE );
    else
        BaseSetLastNTError(Status);

    return NULL;
}

/**************************************************************************
 *           SetFileCompletionNotificationModes   (KERNEL32.@)
 *
 *
 * @implemented
 */
BOOL
WINAPI
SetFileCompletionNotificationModes(IN HANDLE FileHandle,
                                   IN UCHAR Flags)
{
    NTSTATUS Status;
    FILE_IO_COMPLETION_NOTIFICATION_INFORMATION FileInformation;
    IO_STATUS_BLOCK IoStatusBlock;

    if (Flags & ~(FILE_SKIP_COMPLETION_PORT_ON_SUCCESS | FILE_SKIP_SET_EVENT_ON_HANDLE))
    {
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    FileInformation.Flags = Flags;

    Status = NtSetInformationFile(FileHandle,
                                  &IoStatusBlock,
                                  &FileInformation,
                                  sizeof(FileInformation),
                                  FileIoCompletionNotificationInformation);
    if (!NT_SUCCESS(Status))
    {
        /*
         * XP/2003 kernels/drivers (notably afd.sys) do not support
         * FileIoCompletionNotificationInformation and return
         * STATUS_NOT_IMPLEMENTED / STATUS_INVALID_DEVICE_REQUEST /
         * STATUS_INVALID_INFO_CLASS. FILE_SKIP_SET_EVENT_ON_HANDLE alone is a
         * pure optimization hint, so succeeding as a no-op is safe and unblocks
         * Rust polling/wepoll (e.g. ADB's ZeroConfigDriver). Never fake success
         * when FILE_SKIP_COMPLETION_PORT_ON_SUCCESS is requested.
         */
        if ((Flags & FILE_SKIP_COMPLETION_PORT_ON_SUCCESS) == 0 &&
            (Status == STATUS_NOT_IMPLEMENTED ||
             Status == STATUS_INVALID_DEVICE_REQUEST ||
             Status == STATUS_INVALID_INFO_CLASS ||
             Status == STATUS_NOT_SUPPORTED))
        {
            return TRUE;
        }

		DbgPrint("SetFileCompletionNotificationModes::NtSetInformationFile failed with status: %08x\n", Status);
        BaseSetLastNTError(Status);
        return FALSE;
    }

    return TRUE;
}

/***********************************************************************
 *	QueryIoRingCapabilities   (kernelbase.@)
 */
HRESULT WINAPI QueryIoRingCapabilities(IORING_CAPABILITIES *caps)
{
    FIXME( "caps %p stub.\n", caps );

    return E_NOTIMPL;
}