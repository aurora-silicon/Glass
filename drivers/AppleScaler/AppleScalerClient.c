/* SPDX-License-Identifier: MIT */
/* AppleScalerClient.c - see AppleScalerClient.h. */

#include "AppleScalerClient.h"

#include <string.h>

HANDLE AppleScalerOpen(void)
{
    return CreateFileW(APPLE_SCALER_USER_PATH_W, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                       OPEN_EXISTING, 0, NULL);
}

BOOL AppleScalerInfo(HANDLE Device, SCALER_INFO *Info)
{
    DWORD Bytes = 0;

    return DeviceIoControl(Device, IOCTL_SCALER_INFO, NULL, 0, Info, sizeof(*Info), &Bytes, NULL) &&
           Bytes == sizeof(*Info);
}

BOOL AppleScalerRun(HANDLE Device, const SCALER_PICTURE *Source, const SCALER_PICTURE *Target, uint32_t Flags,
                    uint32_t Turns, uint32_t Matrix, SCALER_REPLY *Reply)
{
    SCALER_REQUEST Request;
    SCALER_REPLY Unused;
    DWORD Bytes = 0;

    memset(&Request, 0, sizeof(Request));
    Request.Abi = APPLE_SCALER_ABI;
    Request.Flags = Flags;
    Request.Turns = Turns;
    Request.Matrix = Matrix;
    Request.Source = *Source;
    Request.Target = *Target;
    return DeviceIoControl(Device, IOCTL_SCALER_RUN, &Request, sizeof(Request), Reply != NULL ? Reply : &Unused,
                           sizeof(*Reply), &Bytes, NULL);
}
