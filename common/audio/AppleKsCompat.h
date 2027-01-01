/* SPDX-License-Identifier: MIT */
#ifndef NTASI_COMMON_AUDIO_KS_COMPAT_H
#define NTASI_COMMON_AUDIO_KS_COMPAT_H

/*
 * Shared minimal Win32/SDK typedef shim required before including <ks.h>,
 * <mmreg.h>, and <ksmedia.h> in ARM64 KMDF/ACX audio translation units.
 *
 * Include order (load-bearing):
 *   1. <ntddk.h> (directly or via driver header)
 *   2. "common/audio/AppleKsCompat.h"
 *   3. <ks.h>
 *   4. <mmreg.h>
 *   5. <ksmedia.h>
 *
 * <mmreg.h> must precede <ksmedia.h>: <ksmedia.h> guards
 * KSDATAFORMAT_WAVEFORMATEXTENSIBLE behind
 * `#if defined(_INC_MMSYSTEM) || defined(_INC_MMREG)`.
 *
 * Rationale:
 *   - The pinned WDK ships no Include/km/ks.h, so the SDK's Include/shared
 *     copy is used.  That copy leans on Win32 spellings (<windef.h>) that
 *     kernel headers do not define.
 *   - On ARM64 there is a single calling convention, so CDECL expands empty
 *     for DEFINE_GUIDEX in <ks.h>.
 *   - Defining FLOAT here only lets <ks.h> parse unused DirectSound 3D struct
 *     declarations; no audio driver instantiates or touches FPU/NEON types.
 */

#ifndef CDECL
#define CDECL
#endif

#ifndef BOOL
typedef int BOOL;
#endif
#ifndef FLOAT
typedef float FLOAT;
#endif

typedef unsigned long DWORD;
typedef unsigned short WORD;
typedef unsigned char BYTE;

#ifndef WINAPI
#define WINAPI __stdcall
#endif
#ifndef CALLBACK
#define CALLBACK __stdcall
#endif
#ifndef APIENTRY
#define APIENTRY WINAPI
#endif
#ifndef MAX_PATH
#define MAX_PATH 260
#endif

typedef struct tagRECT {
    LONG left;
    LONG top;
    LONG right;
    LONG bottom;
} RECT;

typedef struct tagSIZE {
    LONG cx;
    LONG cy;
} SIZE;

typedef struct tagPOINT {
    LONG x;
    LONG y;
} POINT;

typedef DWORD COLORREF;
typedef unsigned int UINT;
typedef int INT;

#ifndef NEAR
#define NEAR
#endif
#ifndef FAR
#define FAR
#endif

typedef struct tagBITMAPINFOHEADER {
    DWORD biSize;
    LONG  biWidth;
    LONG  biHeight;
    WORD  biPlanes;
    WORD  biBitCount;
    DWORD biCompression;
    DWORD biSizeImage;
    LONG  biXPelsPerMeter;
    LONG  biYPelsPerMeter;
    DWORD biClrUsed;
    DWORD biClrImportant;
} BITMAPINFOHEADER;

#endif /* NTASI_COMMON_AUDIO_KS_COMPAT_H */
