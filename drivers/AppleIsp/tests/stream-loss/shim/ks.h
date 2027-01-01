/* SPDX-License-Identifier: MIT */
/* The stream classes, as far as the frame loop and the pin states need them. */
#ifndef SHIM_KS_H
#define SHIM_KS_H
#include <ntddk.h>

typedef enum { KSSTATE_STOP, KSSTATE_ACQUIRE, KSSTATE_PAUSE, KSSTATE_RUN } KSSTATE;
typedef enum { KSSTREAM_POINTER_STATE_UNLOCKED, KSSTREAM_POINTER_STATE_LOCKED } KSSTREAM_POINTER_STATE;
typedef struct { int Mode; BOOLEAN Rgb32, Fast; } KSDATAFORMAT;
typedef struct _KSDEVICE { PVOID Context; } *PKSDEVICE;
typedef struct { int x; } KSFILTER_DESCRIPTOR;
typedef struct { int x; } KSDEVICE_DESCRIPTOR;
typedef struct { const KSFILTER_DESCRIPTOR *Descriptor; } *PKSFILTER;
typedef struct _KSPIN { const KSDATAFORMAT *ConnectionFormat; PKSDEVICE Device; PKSFILTER Filter;
                        KMUTEX ProcessingMutex; KSSTATE State; } *PKSPIN;
typedef struct { LONGLONG Time; ULONG Numerator, Denominator; } KSTIME;
typedef struct { ULONG Size, FrameExtent, DataUsed, OptionsFlags; KSTIME PresentationTime; LONGLONG Duration; } KSSTREAM_HEADER, *PKSSTREAM_HEADER;
typedef struct { PUCHAR Data; ULONG Remaining; } KSOFFSET;
typedef struct { PKSSTREAM_HEADER StreamHeader; KSOFFSET OffsetOut; } *PKSSTREAM_POINTER;
#define KSSTREAM_HEADER_OPTIONSF_DURATIONVALID 1u
#define KSSTREAM_HEADER_OPTIONSF_SPLICEPOINT 2u
#define KSSTREAM_HEADER_OPTIONSF_TIMEVALID 4u

PKSDEVICE KsPinGetDevice(PKSPIN Pin);
PKSFILTER KsPinGetParentFilter(PKSPIN Pin);
VOID KsPinAcquireProcessingMutex(PKSPIN Pin);
VOID KsPinReleaseProcessingMutex(PKSPIN Pin);
VOID KsPinAttemptProcessing(PKSPIN Pin, BOOLEAN Asynchronous);
PKSSTREAM_POINTER KsPinGetLeadingEdgeStreamPointer(PKSPIN Pin, KSSTREAM_POINTER_STATE State);
VOID KsStreamPointerUnlock(PKSSTREAM_POINTER P, BOOLEAN Eject);
VOID KsStreamPointerAdvanceOffsetsAndUnlock(PKSSTREAM_POINTER P, ULONG In, ULONG Out, BOOLEAN Eject);
#endif
