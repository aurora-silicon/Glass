/* SPDX-License-Identifier: MIT */
#ifndef SHIM_KSMEDIA_H
#define SHIM_KSMEDIA_H
#include <ks.h>
typedef struct { ULONG ExtendedHeaderSize, dwFrameFlags; LONGLONG PictureNumber, DropCount; } KS_FRAME_INFO, *PKS_FRAME_INFO;
#define KS_VIDEO_FLAG_FRAME 0u
#endif
