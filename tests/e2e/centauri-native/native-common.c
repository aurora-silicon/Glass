/* SPDX-License-Identifier: MIT */
/* Production AppleCentauriCommon/Centauri.c. As in centauri-scan's
 * common-runtime.c, the transport primitives the firmware model owns keep the
 * model's names and the common copies are renamed, so the real CenFaultAt,
 * CenStop, CenRelease, CenRequestRecovery and (unlike the scan rig) the real
 * CenFifo* queues run. */
#include <ntddk.h>
ULONGLONG ReplayInterruptTime(void);
ULONG ReplayRegisterRead(volatile ULONG *Register);
VOID ReplayUnmapIoSpace(PVOID Base, SIZE_T Length);
#undef KeQueryInterruptTime
#define KeQueryInterruptTime ReplayInterruptTime
static __declspec(align(4)) UCHAR PrepareBar[0x20];
/* The registers of FwPrepare's function: firmware loaded (2), not started (0). */
static ULONG PrepareRead(volatile ULONG *Register) {
    SIZE_T offset = (SIZE_T)((PUCHAR)Register - PrepareBar);
    return offset >= sizeof(PrepareBar) ? ReplayRegisterRead(Register) : offset == 8 || offset == 0x18 ? 2 : 0;
}
#define READ_REGISTER_ULONG PrepareRead
/* The doorbell of FwMessages below; nothing else in this file's copy writes one. */
static VOID MessageDoorbell(volatile ULONG *Register, ULONG Value);
#undef WRITE_REGISTER_ULONG
#define WRITE_REGISTER_ULONG MessageDoorbell
#define MmUnmapIoSpace ReplayUnmapIoSpace
#define CenGet16 CommonCenGet16
#define CenGet32 CommonCenGet32
#define CenPut16 CommonCenPut16
#define CenPut32 CommonCenPut32
#define CenPut64 CommonCenPut64
#define CenNow CommonCenNow
#define CenDelay CommonCenDelay
#define CenHealthy CommonCenHealthy
#define CenRaw CommonCenRaw
#define CenRawIndex CommonCenRawIndex
#define CenIndex CommonCenIndex
#define CenPublish CommonCenPublish
#define CenDoorbell CommonCenDoorbell
#define CenMessage CommonCenMessage
/* The platform and bus interfaces of FwPrepare below. */
#include "Centauri.h"
static NTSTATUS PrepareQuery(WDFDEVICE Device, const GUID *Type, PINTERFACE Interface, USHORT Size, USHORT Version, PVOID Data);
static NTSTATUS PrepareLock(PWDF_OBJECT_ATTRIBUTES Attributes, WDFWAITLOCK *Lock);
#define WdfFdoQueryForInterface PrepareQuery
#define WdfWaitLockCreate PrepareLock
#define MmMapIoSpaceEx(Start, Length, Protect) ((PVOID)PrepareBar)
#include "Centauri.c"
#undef WdfFdoQueryForInterface
#undef WdfWaitLockCreate
#include "native.h"
static UINT64 PrepareMemory[2];
static FW_PREPARE *Prepare;
static ULONG PrepareRefuse, PrepareFunction;
static VOID PrepareNothing(PVOID Context) { UNREFERENCED_PARAMETER(Context); }
static ULONG PrepareConfig(PVOID Context, ULONG Type, PVOID Buffer, ULONG Offset, ULONG Length) {
    PCI_COMMON_CONFIG *c = Buffer;
    UNREFERENCED_PARAMETER(Context); UNREFERENCED_PARAMETER(Type); UNREFERENCED_PARAMETER(Offset);
    c->VendorID = 0x106b; c->DeviceID = PrepareFunction == CEN_ALPHA ? 0x1902 : 0x1903;
    return Length;
}
static NTSTATUS PrepareAcquire(PVOID Context, WDFDEVICE Device, ULONG Function, PVOID *Lease) {
    UNREFERENCED_PARAMETER(Context); UNREFERENCED_PARAMETER(Device); UNREFERENCED_PARAMETER(Function);
    *Lease = PrepareMemory; return STATUS_SUCCESS;
}
/* The first request is the context; the ones after it are the window's. */
static NTSTATUS PrepareAllocate(PVOID Lease, SIZE_T Length, SIZE_T Alignment, CEN_DMA *Buffer) {
    ULONG n = Prepare->Requests++;
    UNREFERENCED_PARAMETER(Lease); UNREFERENCED_PARAMETER(Alignment);
    if (n < RTL_NUMBER_OF(Prepare->Asked)) Prepare->Asked[n] = Length;
    if (n && n <= PrepareRefuse) return STATUS_INSUFFICIENT_RESOURCES;
    Buffer->Va = PrepareMemory; Buffer->DeviceAddress = 0x10000000; Buffer->Length = Length;
    Buffer->Token = (PVOID)(ULONG_PTR)(n + 1);
    return STATUS_SUCCESS;
}
static BOOLEAN PrepareQuiesce(PVOID Lease) { UNREFERENCED_PARAMETER(Lease); return TRUE; }
static VOID PrepareFree(PVOID Lease, CEN_DMA *Buffer) { UNREFERENCED_PARAMETER(Lease); Buffer->Token = NULL; ++Prepare->Freed; }
static VOID PrepareRelease(PVOID Lease) { UNREFERENCED_PARAMETER(Lease); ++Prepare->Released; }
static NTSTATUS PrepareLock(PWDF_OBJECT_ATTRIBUTES Attributes, WDFWAITLOCK *Lock) {
    UNREFERENCED_PARAMETER(Attributes); *Lock = NULL; return STATUS_SUCCESS;
}
static NTSTATUS PrepareQuery(WDFDEVICE Device, const GUID *Type, PINTERFACE Interface, USHORT Size, USHORT Version, PVOID Data) {
    UNREFERENCED_PARAMETER(Device); UNREFERENCED_PARAMETER(Version); UNREFERENCED_PARAMETER(Data);
    RtlZeroMemory(Interface, Size);
    if (RtlEqualMemory(Type, &CenBusInterfaceGuid, sizeof(GUID))) {
        BUS_INTERFACE_STANDARD *b = (BUS_INTERFACE_STANDARD *)Interface;
        b->GetBusData = PrepareConfig; b->InterfaceDereference = PrepareNothing;
        return STATUS_SUCCESS;
    }
    if (RtlEqualMemory(Type, &GUID_CENTAURI_PLATFORM_INTERFACE, sizeof(GUID))) {
        CEN_PLATFORM_INTERFACE *i = (CEN_PLATFORM_INTERFACE *)Interface;
        i->Header.Size = Size; i->Header.Version = CEN_PLATFORM_VERSION; i->Header.InterfaceDereference = PrepareNothing;
        i->ChipId = 0x8142; i->BoardId = 815; i->FirmwareProfile = CEN_PROFILE_25G76;
        i->Acquire = PrepareAcquire; i->Allocate = PrepareAllocate; i->Quiesce = PrepareQuiesce;
        i->Free = PrepareFree; i->Release = PrepareRelease;
        return STATUS_SUCCESS;
    }
    return STATUS_NOT_SUPPORTED;
}
VOID FwPrepare(ULONG Function, SIZE_T Wanted, ULONG Refuse, FW_PREPARE *P) {
    static CEN_DEVICE device;
    PHYSICAL_ADDRESS start;
    start.QuadPart = 0xb80200000LL;
    RtlZeroMemory(P, sizeof(*P)); RtlZeroMemory(&device, sizeof(device));
    Prepare = P; PrepareRefuse = Refuse; PrepareFunction = Function;
    device.WindowWanted = Wanted;
    P->Status = CenPrepareWindow(&device, NULL, start, 0x4000, Function);
    P->Length = device.Window.Length;
}
/* The real CenMessage on a context of its own, against a firmware that takes each
 * message at its doorbell. */
#define MESSAGE_INDEX(Array) (0x100u * (Array))
static __declspec(align(8)) UCHAR MessageContext[0x2800];
static FW_MESSAGES *Messages;
static USHORT *MessageIndex(ULONG Array, USHORT Ring) { return (USHORT *)(MessageContext + MESSAGE_INDEX(Array)) + Ring; }
static VOID MessageDoorbell(volatile ULONG *Register, ULONG Value) {
    ULONG n = Messages->Doorbells++;
    USHORT head = *MessageIndex(3, 0), mirror = *MessageIndex(3, 8);
    const UCHAR *d = MessageContext + 0x400 + n % 16 * 16;
    if ((PUCHAR)Register != PrepareBar + 0x1004 || Value != 1 || head != (n + 1) % 16) ++Messages->Wrong;
    if (CommonCenGet32(d) != (1u | 4u << 8) || CommonCenGet32(MessageContext + 0x800 + n % 16 * 512) != n) ++Messages->Wrong;
    if (!n) Messages->FirstMirror = mirror;
    else if (mirror != head && !Messages->Stale++) Messages->FirstStale = n;
    *MessageIndex(1, 0) = head;
}
VOID FwMessages(ULONG Count, FW_MESSAGES *M) {
    static CEN_DEVICE device;
    RtlZeroMemory(M, sizeof(*M)); RtlZeroMemory(&device, sizeof(device)); RtlZeroMemory(MessageContext, sizeof(MessageContext));
    Messages = M;
    device.Function = CEN_ALPHA; device.Bar = PrepareBar; device.BarLength = 0x4000; device.Lease = PrepareMemory;
    device.ExecRegister = 8; device.Doorbell = 0x1004; device.Running = TRUE;
    device.TrCount = device.CrCount = 64; device.MainTr = 0x400; device.MainCr = 0x500; device.Messages = 0x800;
    for (ULONG i = 0; i < 4; ++i) device.Index[i] = MESSAGE_INDEX(i);
    device.Context.Va = MessageContext; device.Context.Length = sizeof(MessageContext);
    for (ULONG i = 0; i < Count && NT_SUCCESS(M->Status); ++i) M->Status = CommonCenMessage(&device, &i, sizeof(i));
}
