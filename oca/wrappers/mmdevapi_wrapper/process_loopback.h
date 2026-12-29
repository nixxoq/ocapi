// process_loopback.h
#ifndef PROCESS_LOOPBACK_H
#define PROCESS_LOOPBACK_H
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include "../loopback_tap/loopback_tap.h"

// Recording side: activates the VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK client of Windows 10 2004.
bool IsProcessLoopbackPath(LPCWSTR path);
HRESULT CreateProcessLoopbackClient(REFIID riid, const PROPVARIANT* params, void** ppv);

// wrapper.cpp
void ConvertFromFloat(const float* fSrc, const WAVEFORMATEXTENSIBLE& destFmt, BYTE* dest, UINT32 frames);
#endif
