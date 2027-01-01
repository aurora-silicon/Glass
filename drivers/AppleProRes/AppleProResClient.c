/* SPDX-License-Identifier: MIT */
/* AppleProResClient.c - see AppleProResClient.h. */

#include "AppleProResClient.h"

#include <string.h>

HANDLE AppleProResOpen(void)
{
    return CreateFileW(APPLE_PRORES_USER_PATH_W, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                       OPEN_EXISTING, 0, NULL);
}

BOOL AppleProResInfo(HANDLE Device, PRORES_INFO *Info)
{
    DWORD Bytes = 0;

    return DeviceIoControl(Device, IOCTL_PRORES_INFO, NULL, 0, Info, sizeof(*Info), &Bytes, NULL) &&
           Bytes == sizeof(*Info);
}

static BOOL Send(HANDLE Device, DWORD Code, PRORES_REQUEST *Request, PRORES_REPLY *Reply)
{
    PRORES_REPLY Unused;
    DWORD Bytes = 0;

    Request->Abi = APPLE_PRORES_ABI;
    return DeviceIoControl(Device, Code, Request, sizeof(*Request), Reply != NULL ? Reply : &Unused, sizeof(*Reply),
                           &Bytes, NULL);
}

BOOL AppleProResDecode(HANDLE Device, const void *Frame, uint32_t FrameBytes, uint32_t Layout,
                       const PRORES_PLANES *Planes, void *Picture, uint32_t PictureBytes, PRORES_REPLY *Reply)
{
    PRORES_REQUEST Request;
    PRORES_PICTURE Format;

    switch (ProResParse((const uint8_t *)Frame, FrameBytes, &Format)) {
    case ProResOk:
        break;
    case ProResNotSupported:
        SetLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    default:
        SetLastError(ERROR_INVALID_DATA);
        return FALSE;
    }
    memset(&Request, 0, sizeof(Request));
    Request.Layout = Layout;
    Request.Source = (uint64_t)(ULONG_PTR)Frame;
    Request.SourceBytes = FrameBytes;
    Request.Target = (uint64_t)(ULONG_PTR)Picture;
    Request.TargetBytes = PictureBytes;
    Request.Width = Format.Width;
    Request.Height = Format.Height;
    Request.Planes = *Planes;
    return Send(Device, IOCTL_PRORES_DECODE, &Request, Reply);
}

BOOL AppleProResEncode(HANDLE Device, const PRORES_FORMAT *Format, const PRORES_PLANES *Planes, const void *Picture,
                       uint32_t PictureBytes, void *Frame, uint32_t FrameBytes, PRORES_REPLY *Reply)
{
    PRORES_REQUEST Request;

    memset(&Request, 0, sizeof(Request));
    Request.Layout = Format->Layout;
    Request.Source = (uint64_t)(ULONG_PTR)Picture;
    Request.SourceBytes = PictureBytes;
    Request.Target = (uint64_t)(ULONG_PTR)Frame;
    Request.TargetBytes = FrameBytes;
    Request.Width = Format->Width;
    Request.Height = Format->Height;
    Request.Planes = *Planes;
    Request.Profile = Format->Profile;
    Request.Primaries = Format->Primaries;
    Request.Transfer = Format->Transfer;
    Request.Matrix = Format->Matrix;
    return Send(Device, IOCTL_PRORES_ENCODE, &Request, Reply);
}
