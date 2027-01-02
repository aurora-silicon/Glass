/* SPDX-License-Identifier: MIT */
/* Exclusive ACPI N1 bus owner. Firmware requirements: ../AppleCentauriCommon/BUS.md. */
#include "../AppleCentauriCommon/CentauriPlatformWdf.h"
#include "../AppleCentauriCommon/CentauriPcieCore.h"
#include "AppleCentauriBusAdt.h"
#include "../../common/smc/AppleSmcClient.h"
#include "../AppleSmcGpio/AppleSmcGpioIoctl.h"
#include "../../common/adt/AppleAdtWin.h"
#include "../../include/AppleSocSleepGate.h"
#include <bcrypt.h>
#if defined(_M_ARM64) || defined(__aarch64__)
#include <intrin.h>
#endif

static const GUID BusGuid={0x496b8280,0x6f25,0x11d0,{0xbe,0xaf,0x08,0,0x2b,0xe2,9,0x2f}};
static const GUID PlatformGuid={0xcf29579d,0x3b50,0x4662,{0xa4,0xb1,0xc2,0x76,0x0c,0xe8,0x22,0x61}};
static const GUID InterruptGuid={0xa2f8ff5d,0xd452,0x4d0f,{0xa4,0x01,0xac,0xf4,0xde,0xe2,0x46,0xe0}};
static const GUID kBusGuidConsoleDisplayState={0x6fe69556u,0x704au,0x47a0u,{0x8fu,0x24u,0xc2u,0x8du,0x93u,0x6fu,0xdau,0x47u}};
static const ULONG Sizes[]={0x200000,0x20000,0x4000,0x1000,4,0x600000};
typedef struct _BUS_CONTEXT {
    WDFDEVICE Device,Children[2]; WDFWAITLOCK Lock;
    CEN_PLATFORM_PROVIDER Provider; struct cen_pcie Pcie;
    PUCHAR Mapped[5],Bars[3]; SIZE_T BarLengths[3];
    UINT64 WindowBases[6];
    PUCHAR Firmware; ULONG FirmwareLength; UCHAR FirmwareHash[32];
    ULONG ChipId; ULONG BoardId;
    ULONG ResetStep, ResetStatus, RomStage, RomRead;
    CHAR TargetType[24];
    BOOLEAN InitialDrain,ColdAdmitted,ResourcesHeld;
    volatile LONG Closing; /* PnP and resume work do not share a callback lock. */
    volatile LONG ConfigReferences;
    ULONG StopCount,StopTrail[12][2]; /* AppleCentauriBusStopV1: step, status */
    WDFWAITLOCK MarkLock; /* the trail and its registry value; taken last */
    volatile LONG RecoveryRequested; /* one fault-recovery restart per start */
    volatile LONG ResumeRequested; /* one standby/hibernate resume restart per start */
    BOOLEAN Suspended; /* D3 hibernate: the N1 is clamped, D0 must reload */
    BOOLEAN WarmSuspended; /* D3 warm S0ix: N1 kept alive; D0 verifies hardware liveness */
    BOOLEAN StandbyClamped; /* Modern Standby SoC sleep: clamped + DART SID0 disabled before sleep */
    BOOLEAN ColdHandoffPreserved; /* BusRelease verified live Aura cold handoff; keep PERST# released */
    WDFWORKITEM ResumeWork;
    WDFWAITLOCK StandbyLock;
    WDFWORKITEM StandbyWork;
    PCALLBACK_OBJECT SleepGateObject;
    PVOID SleepGateRegistration;
    APPLE_SOC_SLEEP_GATE *volatile SleepGate;
    PVOID DisplayStateHandle;
    volatile LONG DisplayOff;
    BOOLEAN (*StandbyQuiet[2])(PVOID Context, BOOLEAN Enter);
    PVOID StandbyContext[2];
    /* The Wi-Fi function's interrupt (BUS.md I1-I13); NULL without one. It
     * belongs to one start: KMDF deletes it after release. NotifyLock covers
     * both and the call itself. */
    WDFINTERRUPT Interrupt;
    KSPIN_LOCK NotifyLock;
    VOID (*Notify)(PVOID Context);
    PVOID NotifyContext;
    volatile LONG Interrupts;
} BUS_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BUS_CONTEXT,BusContext)
typedef struct _CHILD_CONTEXT {
    BUS_CONTEXT *Bus;WDFDEVICE Device;ULONG Function;
    CEN_PLATFORM_INTERFACE Platform;CEN_INTERRUPT_INTERFACE Interrupt;BUS_INTERFACE_STANDARD Config;
    UCHAR Identity[PCI_COMMON_HDR_LENGTH];
} CHILD_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CHILD_CONTEXT,ChildContext)
typedef struct _ALLOCATION {PVOID Base;} ALLOCATION;
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD BusAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE BusPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE BusRelease;
EVT_WDF_DEVICE_D0_ENTRY BusD0Entry;
EVT_WDF_DEVICE_D0_EXIT BusD0Exit;
EVT_WDF_DEVICE_QUERY_STOP BusQueryStop;
EVT_WDF_DEVICE_QUERY_REMOVE BusQueryRemove;
EVT_WDF_DEVICE_SURPRISE_REMOVAL BusSurpriseRemoval;
EVT_WDF_DEVICE_PROCESS_QUERY_INTERFACE_REQUEST ChildQuery;
EVT_WDF_INTERRUPT_ISR BusInterruptIsr;
EVT_WDF_INTERRUPT_DPC BusInterruptDpc;

static VOID DelayUs(void *Context,unsigned Us) {
    LARGE_INTEGER interval;UNREFERENCED_PARAMETER(Context);
    if(Us<50){KeStallExecutionProcessor(Us);return;}
    interval.QuadPart=-(LONGLONG)Us*10;KeDelayExecutionThread(KernelMode,FALSE,&interval);
}
/* Bounds PCIe waits in wall time; a 100 us sleep can last a whole tick. */
static uint64_t NowUs(void *Context){UNREFERENCED_PARAMETER(Context);return KeQueryInterruptTime()/10;}
/* Aura N1 guest calls (src/hv/windows/windows_n1.h in the Aura tree). */
#define N1_READ_CALL    0x4e3152443332ULL /* "N1RD32" */
#define N1_READ_ACK     0x4e3141434b31ULL /* "N1ACK1" */
#define N1_CAPS_ADDRESS 0x4e3143415053ULL /* "N1CAPS" */
#define N1_RELINK_CALL  0x4e31524c4e4bULL /* "N1RLNK" */
#define N1_RELINK_ACK   0x4e31524c414bULL /* "N1RLAK" */
#define N1_TLBI_CALL    0x4e31544c4249ULL /* "N1TLBI" */
#define N1_TLBI_ACK     0x4e31544c414bULL /* "N1TLAK" */
static VOID Hvc(UINT64 X[4]) {
    register UINT64 x0 __asm__("x0")=X[0];register UINT64 x1 __asm__("x1")=X[1];
    register UINT64 x2 __asm__("x2")=X[2];register UINT64 x3 __asm__("x3")=X[3];
    __asm__ __volatile__("hvc #0":"+r"(x0),"+r"(x1),"+r"(x2),"+r"(x3)::"memory");
    X[0]=x0;X[1]=x1;X[2]=x2;X[3]=x3;
}
/* Ask EL2 to re-run the N1 handoff bring-up. The capability is probed through
 * the census call first: every census-capable Aura answers it, and images
 * without relink answer INVALID, so they never receive the relink call. Aura
 * serves N1 calls on the boot CPU only, hence the affinity. */
static int TryRelink(void *Context,uint32_t Info[4],BOOLEAN *Unavailable) {
    UINT64 x[4];KAFFINITY old;int result=1;
    UNREFERENCED_PARAMETER(Context);
    old=KeSetSystemAffinityThreadEx((KAFFINITY)1);
    x[0]=N1_READ_CALL;x[1]=N1_CAPS_ADDRESS;x[2]=1;x[3]=0;Hvc(x);
    Info[0]=(uint32_t)x[1];Info[1]=(uint32_t)x[2];Info[2]=Info[3]=0;
    if(x[0]==N1_READ_ACK && x[1]==0 && (x[2]&1)) {
        BOOLEAN versioned=x[3]==1;
        x[0]=N1_RELINK_CALL;x[1]=0;x[2]=1;x[3]=0;Hvc(x);
        Info[2]=(uint32_t)x[1];Info[3]=(uint32_t)x[2];
        result=x[0]==N1_RELINK_ACK && x[1]==0?0:-1;
        if(Unavailable && versioned && x[0]==N1_RELINK_ACK && x[1]==(UINT64)-1 && !x[2] && x[3]==1)
            *Unavailable=TRUE;
    }
    KeRevertToUserAffinityThreadEx(old);
    return result;
}
static int Relink(void *Context,uint32_t Info[4]) {
    return TryRelink(Context,Info,NULL);
}
/* T8152 Gen3 DART TLB invalidation via Aura EL2 (shared TLBI aperture stays
 * outside guest Stage-2). Only SID 0 is permitted; boot CPU affinity matches
 * the census/relink HVC contract. */
static int Gen3Tlbi(BUS_CONTEXT *b,uint32_t Sid) {
    UINT64 x[4];KAFFINITY old;int result;
    UNREFERENCED_PARAMETER(b);
    if(Sid!=0)return -1;
    old=KeSetSystemAffinityThreadEx((KAFFINITY)1);
    x[0]=N1_TLBI_CALL;x[1]=Sid;x[2]=1;x[3]=0;Hvc(x);
    result=(x[0]==N1_TLBI_ACK && x[1]==0)?0:-1;
    KeRevertToUserAffinityThreadEx(old);
    return result;
}
static PUCHAR Register(BUS_CONTEXT *b,enum cen_pcie_space Space,unsigned Function,ULONG Offset,unsigned Width) {
    ULONG index;SIZE_T delta=Offset;
    if((Width!=2 && Width!=4) || (Offset&(Width-1)))return NULL;
    switch(Space) {
    case CEN_ECAM:
        if(Function>3 || Offset>0x1000-Width)return NULL;
        index=0;delta+=(Function==3?0:0x100000+Function*0x1000);break;
    case CEN_PORT:index=2;break;
    case CEN_PHY:index=3;break;
    case CEN_PAD:index=4;break;
    default:return NULL;
    }
    return b->Mapped[index] && delta<=Sizes[index]-Width?b->Mapped[index]+delta:NULL;
}
static int ReadPcie(void *Context,enum cen_pcie_space Space,unsigned Function,uint32_t Offset,unsigned Width,uint32_t *Value) {
    PUCHAR r=Register(Context,Space,Function,Offset,Width);if(!r)return -1;
    *Value=Width==2?READ_REGISTER_USHORT((PUSHORT)r):READ_REGISTER_ULONG((PULONG)r);return 0;
}
static int WritePcie(void *Context,enum cen_pcie_space Space,unsigned Function,uint32_t Offset,unsigned Width,uint32_t Value) {
    PUCHAR r=Register(Context,Space,Function,Offset,Width);if(!r)return -1;
    if(Width==2)WRITE_REGISTER_USHORT((PUSHORT)r,(USHORT)Value);else WRITE_REGISTER_ULONG((PULONG)r,Value);
    KeMemoryBarrier();return 0;
}
static int ReadCore(void *Context,enum cen_space Space,unsigned Function,uint32_t Offset,uint32_t *Value) {
    BUS_CONTEXT *b=Context;PUCHAR r;
    if(Space==CEN_PCI)return ReadPcie(b,CEN_ECAM,Function,Offset,4,Value);
    if(Offset&3)return -1;
    if(Space==CEN_DART) {if(Offset>Sizes[1]-4 || !b->Mapped[1])return -1;r=b->Mapped[1]+Offset;}
    else {if(Function>2 || !b->Bars[Function] || Offset>b->BarLengths[Function]-4)return -1;r=b->Bars[Function]+Offset;}
    *Value=READ_REGISTER_ULONG((PULONG)r);return 0;
}
static int WriteCore(void *Context,enum cen_space Space,unsigned Function,uint32_t Offset,uint32_t Value) {
    BUS_CONTEXT *b=Context;PUCHAR r;
    if(Space==CEN_PCI)return WritePcie(b,CEN_ECAM,Function,Offset,4,Value);
    if(Offset&3)return -1;
    if(Space==CEN_DART) {
        if(Offset==CEN_DART_GEN3_TLBI_REG)return Gen3Tlbi(b,Value);
        if(Offset>Sizes[1]-4 || !b->Mapped[1])return -1;
        r=b->Mapped[1]+Offset;
    }
    else {if(Function>2 || !b->Bars[Function] || Offset>b->BarLengths[Function]-4)return -1;r=b->Bars[Function]+Offset;}
    WRITE_REGISTER_ULONG((PULONG)r,Value);KeMemoryBarrier();return 0;
}
static int Barrier(void *Context){UNREFERENCED_PARAMETER(Context);KeMemoryBarrier();return 0;}
static void DelayMs(void *Context,unsigned Ms){DelayUs(Context,Ms*1000);}
/* Only on a quarantined T8142 restart. Aura cannot wait for the SMC
 * under the global HV lock on NV2. Ask the Windows SMC owner to perform
 * the board's fixed reset with PERST held. No mailbox or key access here. */
static NTSTATUS ResetN1Owner(void) {
    APPLE_SMC_CLIENT client;IO_STATUS_BLOCK iosb={0};KEVENT done;PIRP irp;
    NTSTATUS status;
    AppleSmcClientInit(&client);
    status=AppleSmcClientOpen(&client,WdfDriverWdmGetDriverObject(WdfGetDriver()),FILE_READ_DATA);
    if(!NT_SUCCESS(status)) {
        AppleSmcClientClose(&client);
        return status;
    }
    if(!AppleDeviceHandleAcquire(&client.Device)) {
        AppleSmcClientClose(&client);
        return STATUS_DEVICE_NOT_READY;
    }
    KeInitializeEvent(&done,NotificationEvent,FALSE);
    irp=IoBuildDeviceIoControlRequest(IOCTL_INTERNAL_APPLE_SMC_N1_RESET,
        client.Device.DeviceObject,NULL,0,NULL,0,TRUE,&done,&iosb);
    if(!irp)status=STATUS_INSUFFICIENT_RESOURCES;
    else {
        IoGetNextIrpStackLocation(irp)->FileObject=client.Device.FileObject;
        status=IoCallDriver(client.Device.DeviceObject,irp);
        if(status==STATUS_PENDING) {
            KeWaitForSingleObject(&done,Executive,KernelMode,FALSE,NULL);
            status=iosb.Status;
        }
    }
    AppleDeviceHandleRelease(&client.Device);
    AppleSmcClientClose(&client);
    return status;
}
static int ResetHeld(void *Context) {
    BUS_CONTEXT *b=Context;
    uint32_t v,streams,sid; NTSTATUS status;
    b->ResetStatus=STATUS_INVALID_DEVICE_STATE;
    b->ResetStep=1;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL || !b->Pcie.clamped ||
       ReadPcie(b,CEN_PAD,0,0,4,&v) || (v&15)!=2 ||
       ReadPcie(b,CEN_ECAM,3,4,2,&v) || (v&7) ||
       ReadPcie(b,CEN_ECAM,3,0x18,4,&v) || (v&0xffffff))return -1;
    b->ResetStep=2;
    /* Reject any inherited stream. Never clear a mapping to force a reset. */
    {
        uint32_t p3=0;
        if(ReadCore(b,CEN_DART,0,8,&p3) ||
           ReadCore(b,CEN_DART,0,0x200,&v) || (v&1) ||
           ((p3&0xffffu)<0x300u && (ReadCore(b,CEN_DART,0,0x80,&v) || (v&0x80000000u))) ||
           ReadCore(b,CEN_DART,0,12,&v))return -1;
    }
    streams=v&511u;
    if(!streams || streams>256)return -1;
    for(sid=0;sid<streams;sid++)
        if(ReadCore(b,CEN_DART,0,0x1000+4*sid,&v) || v ||
           ReadCore(b,CEN_DART,0,0x1400+4*sid,&v) || v)return -1;
    b->ResetStep=3;
    status=ResetN1Owner();
    b->ResetStatus=(ULONG)status;
    if(status!=STATUS_SUCCESS)return -1;
    /* Match the board's 50 ms release plus 100 ms pre-training settle. */
    DelayMs(b,150);
    b->ResetStep=4;
    return 0;
}
static int Allocate(void *Context,size_t Bytes,struct cen_memory *Memory) {
    BUS_CONTEXT *b=Context;
    PHYSICAL_ADDRESS low={0},high,boundary={0},pa;ALLOCATION *a;
    MEMORY_CACHING_TYPE cache;
    high.QuadPart=(1LL<<42)-1;
    if(!Bytes || Bytes>64*1024*1024 || (Bytes&0x3fff))return -1;
    a=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*a),CEN_TAG);if(!a)return -1;
    /* The DART sees only the physical address, which must be 16 KiB aligned.
     * Windows maps contiguous memory with 4 KiB pages at an unrelated VA, and
     * freeing then reallocating returns the same block, so demanding a
     * congruent VA failed deterministically on J813 (N1-11, CEN_MEMORY).
     * Keep DART page tables (allocated during cen_core_init before tables.va is
     * populated) MmNonCached so the DART walker sees PTEs without cache cleans,
     * while endpoint DMA buffers use MmCached (pcie@1cb0000000 is hardware
     * dma-coherent) so ring descriptors and packet buffers stay in CPU cache. */
    cache=(!b || !b->Provider.Core.tables.va)?MmNonCached:MmCached;
    a->Base=MmAllocateContiguousMemorySpecifyCacheNode(Bytes+0x4000,low,high,boundary,cache,MM_ANY_NODE_OK);
    if(a->Base) {
        SIZE_T offset;pa=MmGetPhysicalAddress(a->Base);
        offset=(SIZE_T)(-(UINT64)pa.QuadPart)&0x3fff;
        Memory->va=(PUCHAR)a->Base+offset;Memory->pa=pa.QuadPart+offset;Memory->size=Bytes;Memory->token=a;return 0;
    }
    ExFreePoolWithTag(a,CEN_TAG);return -1;
}
static void Free(void *Context,struct cen_memory *Memory) {
    ALLOCATION *a=Memory->token;UNREFERENCED_PARAMETER(Context);
    MmFreeContiguousMemory(a->Base);ExFreePoolWithTag(a,CEN_TAG);
}
static int MapBar(BUS_CONTEXT *b,unsigned Function) {
    PHYSICAL_ADDRESS pa;SIZE_T length=b->Pcie.bar_size[Function];
    if(length<0x4000 || length>0x200000)return -1;
    if(b->Bars[Function]) {
        if(b->BarLengths[Function]==length)return 0;
        if(b->Children[0] || b->Children[1])return -1;
        MmUnmapIoSpace(b->Bars[Function],b->BarLengths[Function]);b->Bars[Function]=NULL;
    }
    {
        UINT64 barWindow=b->WindowBases[5];
        if(!barWindow)return -1;
        pa.QuadPart=(LONGLONG)(barWindow+(UINT64)Function*0x200000ULL);
    }
    b->Bars[Function]=MmMapIoSpaceEx(pa,length,PAGE_READWRITE|PAGE_NOCACHE);
    if(!b->Bars[Function])return -1;b->BarLengths[Function]=length;return 0;
}
static int PrepareRadio(void *Context,unsigned Function,uint64_t Msi) {
    BUS_CONTEXT *b=Context;if(cen_pcie_prepare(&b->Pcie,Function,Msi))return -1;return MapBar(b,Function);
}
static int Cycle(void *Context){return cen_pcie_cycle(&((BUS_CONTEXT *)Context)->Pcie);}
static VOID BusMark(BUS_CONTEXT *b,ULONG Step,NTSTATUS Status);
/* Verify live hardware is already in Aura's cold-ROM handoff state (link up,
 * PERST# released, BME clear on every function, Control ROM stage 0, DART SID0
 * disabled). Used during post-S4 BusRelease so teardown does not re-clamp a
 * freshly cold-booted link that Hyper-V/NV2 cannot relink via EL2 SMC. */
static BOOLEAN BusLiveColdHandoff(BUS_CONTEXT *b) {
    uint32_t pad=0,linksts=0,id=0,buses=0,rcmd=0,ep0=0,bar0=0,bar0hi=0,cmd=0,stage=0,tcr=0,ttbr=0;
    unsigned f;
    if(!b->Mapped[0] || !b->Mapped[1] || !b->Mapped[2] || !b->Mapped[4] || !b->Bars[0])return FALSE;
    if(ReadPcie(b,CEN_PAD,0,0,4,&pad) || (pad&15u)!=3u || (pad&(1u<<21)))return FALSE;
    if(ReadPcie(b,CEN_PORT,0,0x208,4,&linksts) || !(linksts&1u))return FALSE;
    if(ReadPcie(b,CEN_ECAM,3,0,4,&id))return FALSE;
    if((id&0xffffu)!=0x106bu || (id>>16)<0x1000u || (id>>16)>0x10ffu)
        return FALSE;
    if(ReadPcie(b,CEN_ECAM,3,0x18,4,&buses) || (buses&0x00ffffffu)!=0x00010100u)return FALSE;
    if(ReadPcie(b,CEN_ECAM,3,4,2,&rcmd) || (rcmd&6u)!=2u)return FALSE;
    if(ReadPcie(b,CEN_ECAM,0,0,4,&ep0) || (ep0!=0x1900106bu && ep0!=0x1901106bu))return FALSE;
    if(ReadPcie(b,CEN_ECAM,0,0x10,4,&bar0) || (bar0&~0xfu)!=0x80000000u)return FALSE;
    if((bar0&6u)==4u && (ReadPcie(b,CEN_ECAM,0,0x14,4,&bar0hi) || bar0hi!=0u))return FALSE;
    if(ReadPcie(b,CEN_ECAM,0,4,2,&cmd) || (cmd&6u)!=2u)return FALSE;
    for(f=1;f<3;f++) {
        uint32_t fid=0,fcmd=0;
        if(ReadPcie(b,CEN_ECAM,f,0,4,&fid))return FALSE;
        if((fid&0xffffu)==0xffffu)continue;
        if(f==1 ? fid!=0x1902106bu : (fid!=0x1903106bu && fid!=0x1181106bu))return FALSE;
        if(ReadPcie(b,CEN_ECAM,f,4,2,&fcmd) || (fcmd&4u)!=0u)return FALSE;
    }
    if(ReadCore(b,CEN_BAR,0,0x8000,&stage) || stage!=0u)return FALSE;
    if(ReadCore(b,CEN_DART,0,0x1000,&tcr) || tcr!=0u)return FALSE;
    if(ReadCore(b,CEN_DART,0,0x1400,&ttbr) || ttbr!=0u)return FALSE;
    b->ColdHandoffPreserved=TRUE;
    BusMark(b,0x29,STATUS_SUCCESS);
    return TRUE;
}
static int Quiet(void *Context,int Function) {
    BUS_CONTEXT *b=Context;
    if(Function<0 && InterlockedCompareExchange(&b->Closing,0,0) && BusLiveColdHandoff(b))
        return 0;
    /* The first drain also returns the cold endpoint to ROM with BME clear. */
    if(Function<0 && !b->InitialDrain) {
        uint32_t stage;
        /* Cold ROM straight from Aura's handoff or EL2 relink, BME clear on
         * every function: admit it as drained, as Linux does. The measured
         * port cycle runs at ROM stage 4 during boot instead. */
        if(!cen_pcie_cold(&b->Pcie) && !ReadCore(b,CEN_BAR,0,0x8000,&stage) && !stage) {
            b->InitialDrain=TRUE;b->ColdAdmitted=TRUE;return 0;
        }
        if(cen_pcie_cycle(&b->Pcie))return -1;b->InitialDrain=TRUE;return 0;
    }
    return cen_pcie_quiet(&b->Pcie,Function);
}
static int Authenticate(void *Context,const void *Firmware,size_t Length) {
    BUS_CONTEXT *b=Context;BCRYPT_ALG_HANDLE alg=NULL;UCHAR digest[32];NTSTATUS status;
    if(Firmware!=b->Firmware || Length!=b->FirmwareLength)return -1;
    status=BCryptOpenAlgorithmProvider(&alg,BCRYPT_SHA256_ALGORITHM,NULL,0);
    if(NT_SUCCESS(status))status=BCryptHash(alg,NULL,0,(PUCHAR)Firmware,(ULONG)Length,digest,sizeof(digest));
    if(alg)BCryptCloseAlgorithmProvider(alg,0);
    return NT_SUCCESS(status) && RtlCompareMemory(digest,b->FirmwareHash,32)==32?0:-1;
}
static ULONG BusDetectAdtChipId(void) {
#if defined(_M_ARM64)
    return AppleAdtWinDetectChipId();
#else
    return 0;
#endif
}
#if defined(_M_ARM64)
static VOID BusReadLiveAdtN1Windows(APPLE_CENTAURI_ADT_WINDOWS *Out) {
    ULONG chipId;
    APPLE_ADT_WIN_MAP full;
    if(!Out)return;
    RtlZeroMemory(Out,sizeof(*Out));
    chipId=BusDetectAdtChipId();
    if(chipId==0u)return;
    if(AppleAdtWinMapForChip(chipId,&full)) {
        int found=AppleCentauriAdtDiscoverWindows(full.Bytes,full.Size,Out);
        AppleAdtWinUnmap(&full);
        if(found)return;
    }
    if(AppleCentauriIsN1CapableChipId(chipId)) {
        Out->Valid=1u;
        Out->ChipId=chipId;
        Out->IsGen3Apcie=(chipId==0x8152u)?1u:0u;
        Out->HasLiveWindows=0u;
    }
}
#endif
static VOID BusReadLiveAdtIdentity(BUS_CONTEXT *b,ULONG *AdtBoardIdOut) {
    if(AdtBoardIdOut)*AdtBoardIdOut=0;
    b->TargetType[0]='\0';
#if defined(_M_ARM64) || defined(__aarch64__)
    {
        APPLE_ADT_WIN_MAP probe;
        APPLE_ADT_WIN_MAP full;
        uint32_t chipId,boardId=0;
        int haveBoardId=0;
        if(!AppleAdtWinMapProbe(&probe))return;
        chipId=probe.ChipId;
        (void)AppleAdtQueryTargetType(probe.Bytes,probe.Size,b->TargetType,sizeof(b->TargetType),1u);
        if(AdtBoardIdOut)haveBoardId=AppleAdtDetectBoardId(probe.Bytes,probe.Size,&boardId);
        AppleAdtWinUnmap(&probe);
        if(AdtBoardIdOut && !haveBoardId && chipId!=0u && AppleAdtWinMapForChip(chipId,&full)) {
            haveBoardId=AppleAdtDetectBoardId(full.Bytes,full.Size,&boardId);
            AppleAdtWinUnmap(&full);
        }
        if(AdtBoardIdOut && haveBoardId)*AdtBoardIdOut=boardId;
    }
#else
    UNREFERENCED_PARAMETER(b);UNREFERENCED_PARAMETER(AdtBoardIdOut);
#endif
}
static NTSTATUS TryLoadFirmwarePath(BUS_CONTEXT *b,PCWSTR PathStr,ULONG BoardId) {
    UNICODE_STRING path;OBJECT_ATTRIBUTES attributes;HANDLE file=NULL;
    IO_STATUS_BLOCK io;FILE_STANDARD_INFORMATION info;NTSTATUS status;
    RtlInitUnicodeString(&path,PathStr);
    InitializeObjectAttributes(&attributes,&path,OBJ_KERNEL_HANDLE|OBJ_CASE_INSENSITIVE,NULL,NULL);
    status=ZwCreateFile(&file,FILE_READ_DATA|SYNCHRONIZE,&attributes,&io,NULL,FILE_ATTRIBUTE_NORMAL,FILE_SHARE_READ,
        FILE_OPEN,FILE_NON_DIRECTORY_FILE|FILE_SYNCHRONOUS_IO_NONALERT,NULL,0);
    if(!NT_SUCCESS(status))return status;
    status=ZwQueryInformationFile(file,&io,&info,sizeof(info),FileStandardInformation);
    if(NT_SUCCESS(status) && (info.EndOfFile.QuadPart<0x30 || info.EndOfFile.QuadPart>64*1024*1024))status=STATUS_INVALID_IMAGE_FORMAT;
    if(NT_SUCCESS(status)) {
        b->FirmwareLength=(ULONG)info.EndOfFile.QuadPart;
        b->Firmware=ExAllocatePool2(POOL_FLAG_NON_PAGED,b->FirmwareLength,CEN_TAG);
        if(!b->Firmware)status=STATUS_INSUFFICIENT_RESOURCES;
        else {
            status=ZwReadFile(file,NULL,NULL,NULL,&io,b->Firmware,b->FirmwareLength,NULL,NULL);
            if(NT_SUCCESS(status) && io.Information!=b->FirmwareLength)status=STATUS_END_OF_FILE;
        }
    }
    ZwClose(file);
    if(NT_SUCCESS(status) && Authenticate(b,b->Firmware,b->FirmwareLength)==0) {
        b->BoardId=BoardId;
        return STATUS_SUCCESS;
    }
    if(NT_SUCCESS(status))status=STATUS_INVALID_IMAGE_HASH;
    if(b->Firmware){ExFreePoolWithTag(b->Firmware,CEN_TAG);b->Firmware=NULL;}
    b->FirmwareLength=0;
    return status;
}
static NTSTATUS LoadFirmware(BUS_CONTEXT *b) {
    DECLARE_CONST_UNICODE_STRING(name,L"FirmwareSha256");
    /* Each FTAB is board-specific; authenticate inside the candidate loop so a
     * universal multi-board Windows image carrying multiple *-ftab.bin files
     * tries the live ADT target-type first and falls through on hash mismatch. */
    static const PCWSTR j813Paths[3]={
        L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\j815-ftab.bin",
        L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\j813-ftab.bin",
        L"\\SystemRoot\\System32\\drivers\\AppleN1-25G76.ftab",
    };
    static const PCWSTR t8152Paths[1]={
        L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\j804-ftab.bin",
    };
    static const PCWSTR t6050Paths[8]={
        L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\j714s-ftab.bin",
        L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\j716s-ftab.bin",
        L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\j714c-ftab.bin",
        L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\j716c-ftab.bin",
        L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\k114s-ftab.bin",
        L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\k116s-ftab.bin",
        L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\k114c-ftab.bin",
        L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\k116c-ftab.bin",
    };
    BOOLEAN isT605x=(b->ChipId==0x6050u || b->ChipId==0x6051u);
    const PCWSTR *paths=isT605x?t6050Paths:(b->Pcie.t8152?t8152Paths:j813Paths);
    ULONG pathCount=isT605x?RTL_NUMBER_OF(t6050Paths):(b->Pcie.t8152?RTL_NUMBER_OF(t8152Paths):RTL_NUMBER_OF(j813Paths));
    WDFKEY key;ULONG length=0,type=0,i,adtBoardId=0;
    uint32_t resolvedBoardId=0u;
    NTSTATUS status,lastStatus=STATUS_OBJECT_NAME_NOT_FOUND;
    b->BoardId=0;
    BusReadLiveAdtIdentity(b,&adtBoardId);
    if(!AppleCentauriResolveLiveBoardId(adtBoardId,&resolvedBoardId)) {
        DbgPrintEx(DPFLTR_IHVDRIVER_ID,DPFLTR_ERROR_LEVEL,
            "AppleCentauriBus: live ADT board-id unavailable or invalid (chip=0x%lx target=%s board=0x%lx); failing closed\n",
            b->ChipId,b->TargetType[0]?b->TargetType:"<unknown>",adtBoardId);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    status=WdfDeviceOpenRegistryKey(b->Device,PLUGPLAY_REGKEY_DEVICE,KEY_READ,WDF_NO_OBJECT_ATTRIBUTES,&key);
    if(!NT_SUCCESS(status))return status;
    status=WdfRegistryQueryValue(key,&name,sizeof(b->FirmwareHash),b->FirmwareHash,&length,&type);WdfRegistryClose(key);
    if(!NT_SUCCESS(status) || type!=REG_BINARY || length!=32)return STATUS_INVALID_IMAGE_HASH;
    if(b->TargetType[0]!='\0') {
        static const WCHAR kPrefix[]=L"\\SystemRoot\\System32\\drivers\\aurora-firmware\\apple\\centauri\\";
        static const WCHAR kSuffix[]=L"-ftab.bin";
        WCHAR dynPath[160];size_t pos=0,k;
        for(k=0;kPrefix[k]!=L'\0' && pos+1<RTL_NUMBER_OF(dynPath);k++)dynPath[pos++]=kPrefix[k];
        for(k=0;b->TargetType[k]!='\0' && pos+1<RTL_NUMBER_OF(dynPath);k++)dynPath[pos++]=(WCHAR)(unsigned char)b->TargetType[k];
        for(k=0;kSuffix[k]!=L'\0' && pos+1<RTL_NUMBER_OF(dynPath);k++)dynPath[pos++]=kSuffix[k];
        dynPath[pos]=L'\0';
        status=TryLoadFirmwarePath(b,dynPath,resolvedBoardId);
        if(NT_SUCCESS(status))return STATUS_SUCCESS;
        if(status!=STATUS_OBJECT_NAME_NOT_FOUND)lastStatus=status;
    }
    for(i=0;i<pathCount;i++) {
        status=TryLoadFirmwarePath(b,paths[i],resolvedBoardId);
        if(NT_SUCCESS(status))return STATUS_SUCCESS;
        if(status!=STATUS_OBJECT_NAME_NOT_FOUND || lastStatus==STATUS_OBJECT_NAME_NOT_FOUND)lastStatus=status;
    }
    return lastStatus;
}
/* The Wi-Fi image names its own build: "Rev a.b.c" (e.g. "Rev 92.4.10" or
 * "Rev 72.129.725"). Returns (a << 16) | (min(b,255) << 8) | min(c,255) from
 * the first well-formed occurrence, 0 if none. Minor and patch are clamped
 * rather than rejected when > 255 so real Apple N1 builds (such as J813 25G76
 * "Rev 72.129.725") do not fail parsing and fall back to 0. */
static ULONG FirmwareRevision(const UCHAR *Image, ULONG Length) {
    ULONG i,j,part,value[3],digits;
    for(i=0;Image && i+8<=Length;i++) {
        if(Image[i]!='R'||Image[i+1]!='e'||Image[i+2]!='v'||Image[i+3]!=' ')continue;
        j=i+4;
        for(part=0;part<3;part++) {
            value[part]=0;digits=0;
            while(j<Length && Image[j]>='0' && Image[j]<='9' && digits<5){value[part]=value[part]*10+(Image[j]-'0');j++;digits++;}
            if(!digits)break;
            if(part==0 && value[0]>65535)break;
            if(part<2){if(j>=Length||Image[j]!='.')break;j++;}
            else if(j<Length && Image[j]>='0' && Image[j]<='9')break;
        }
        if(part==3) {
            ULONG minor=value[1]>255?255:value[1];
            ULONG patch=value[2]>255?255:value[2];
            return (value[0]<<16)|(minor<<8)|patch;
        }
    }
    return 0;
}
static VOID ConfigReference(PVOID Context) {
    CHILD_CONTEXT *c=Context;
    WdfObjectReference(c->Device);WdfObjectReference(c->Bus->Device);
    InterlockedIncrement(&c->Bus->ConfigReferences);
}
static VOID ConfigDereference(PVOID Context) {
    CHILD_CONTEXT *c=Context;WDFDEVICE child=c->Device,parent=c->Bus->Device;
    InterlockedDecrement(&c->Bus->ConfigReferences);
    WdfObjectDereference(parent);WdfObjectDereference(child);
}
static ULONG ConfigRead(PVOID Context,ULONG Which,PVOID Buffer,ULONG Offset,ULONG Length) {
    CHILD_CONTEXT *c=Context;
    if(Which!=PCI_WHICHSPACE_CONFIG || !Buffer || Offset>sizeof(c->Identity) || Length>sizeof(c->Identity)-Offset)return 0;
    /* This is the immutable identity/header interface used by CenPrepare.
     * Never access ECAM from a consumer during reset, power-down or removal. */
    RtlCopyMemory(Buffer,c->Identity+Offset,Length);
    return Length;
}
static ULONG ConfigWrite(PVOID Context,ULONG Which,PVOID Buffer,ULONG Offset,ULONG Length) {
    UNREFERENCED_PARAMETER(Context);UNREFERENCED_PARAMETER(Which);UNREFERENCED_PARAMETER(Buffer);
    UNREFERENCED_PARAMETER(Offset);UNREFERENCED_PARAMETER(Length);return 0;
}
NTSTATUS ChildQuery(WDFDEVICE Device,LPGUID Guid,PINTERFACE Interface,PVOID Data) {
    CHILD_CONTEXT *c=ChildContext(Device);UNREFERENCED_PARAMETER(Guid);UNREFERENCED_PARAMETER(Interface);UNREFERENCED_PARAMETER(Data);
    return InterlockedCompareExchange(&c->Bus->Closing,0,0)?STATUS_DELETE_PENDING:STATUS_SUCCESS;
}
static NTSTATUS MakeChildren(BUS_CONTEXT *b) {
    unsigned i;NTSTATUS status;WDF_QUERY_INTERFACE_CONFIG query;
    for(i=0;i<2;i++) {
        PWDFDEVICE_INIT init=WdfPdoInitAllocate(b->Device);WDF_OBJECT_ATTRIBUTES a;WDF_PDO_EVENT_CALLBACKS callbacks;
        UNICODE_STRING id,instance;CHILD_CONTEXT *c;
        if(!init)return STATUS_INSUFFICIENT_RESOURCES;
        RtlInitUnicodeString(&id,i?L"AURORA\\N1BETA":L"AURORA\\N1ALPHA");RtlInitUnicodeString(&instance,i?L"2":L"1");
        status=WdfPdoInitAssignDeviceID(init,&id);if(NT_SUCCESS(status))status=WdfPdoInitAddHardwareID(init,&id);
        if(NT_SUCCESS(status))status=WdfPdoInitAssignInstanceID(init,&instance);
        if(!NT_SUCCESS(status)){WdfDeviceInitFree(init);return status;}
        /* No PnP resources for a radio PDO: its BAR lies inside this device's
         * exclusive BAR-window grant and would fail arbitration (Code 12). The
         * platform interface carries the sub-allocated range instead. */
        WDF_PDO_EVENT_CALLBACKS_INIT(&callbacks);WdfPdoInitSetEventCallbacks(init,&callbacks);
        WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a,CHILD_CONTEXT);a.ExecutionLevel=WdfExecutionLevelPassive;
        status=WdfDeviceCreate(&init,&a,&b->Children[i]);if(!NT_SUCCESS(status)){if(init)WdfDeviceInitFree(init);return status;}
        c=ChildContext(b->Children[i]);c->Bus=b;c->Device=b->Children[i];c->Function=i+1;
        READ_REGISTER_BUFFER_UCHAR(b->Mapped[0]+0x100000+c->Function*0x1000,c->Identity,sizeof(c->Identity));
        status=CenPlatformProviderBindRadio(&b->Provider,i+1,WdfDeviceWdmGetDeviceObject(b->Children[i]));if(!NT_SUCCESS(status))return status;
    }
    for(i=0;i<2;i++) {
        CHILD_CONTEXT *c=ChildContext(b->Children[i]);
        status=CenPlatformProviderDescribe(&b->Provider,&c->Platform);if(!NT_SUCCESS(status))return status;
        if(!b->Bars[c->Function] || b->BarLengths[c->Function]<0x4000 || !b->WindowBases[5])return STATUS_DEVICE_CONFIGURATION_ERROR;
        c->Platform.BarStart.QuadPart=(LONGLONG)(b->WindowBases[5]+(UINT64)c->Function*0x200000ULL);c->Platform.BarLength=(ULONG)b->BarLengths[c->Function];
        WDF_QUERY_INTERFACE_CONFIG_INIT(&query,(PINTERFACE)&c->Platform,&PlatformGuid,ChildQuery);
        status=WdfDeviceAddQueryInterface(b->Children[i],&query);if(!NT_SUCCESS(status))return status;
        if(c->Function==CEN_ALPHA) {
            CenPlatformProviderDescribeInterrupt(&b->Provider,&c->Interrupt);
            WDF_QUERY_INTERFACE_CONFIG_INIT(&query,(PINTERFACE)&c->Interrupt,&InterruptGuid,ChildQuery);
            status=WdfDeviceAddQueryInterface(b->Children[i],&query);if(!NT_SUCCESS(status))return status;
        }
        c->Config.Size=sizeof(c->Config);c->Config.Version=1;c->Config.Context=c;c->Config.InterfaceReference=ConfigReference;
        c->Config.InterfaceDereference=ConfigDereference;c->Config.GetBusData=ConfigRead;c->Config.SetBusData=ConfigWrite;
        WDF_QUERY_INTERFACE_CONFIG_INIT(&query,(PINTERFACE)&c->Config,&BusGuid,ChildQuery);
        status=WdfDeviceAddQueryInterface(b->Children[i],&query);if(!NT_SUCCESS(status))return status;
    }
    for(i=0;i<2;i++){status=WdfFdoAddStaticChild(b->Device,b->Children[i]);if(!NT_SUCCESS(status))return status;}
    return STATUS_SUCCESS;
}
static VOID Unmap(BUS_CONTEXT *b) {
    unsigned i;
    for(i=0;i<3;i++)if(b->Bars[i]){MmUnmapIoSpace(b->Bars[i],b->BarLengths[i]);b->Bars[i]=NULL;}
    for(i=0;i<5;i++)if(b->Mapped[i]){MmUnmapIoSpace(b->Mapped[i],Sizes[i]);b->Mapped[i]=NULL;}
    if(b->Firmware){ExFreePoolWithTag(b->Firmware,CEN_TAG);b->Firmware=NULL;}b->ResourcesHeld=FALSE;
}
/* One bounded record per start, success or failure, so a hardware start
 * names its stage: phase 0 ok, 1 PCIe init, 2 BAR map, 3 ROM stage,
 * 4 core init (first drain), 5 firmware boot, 6 children. */
static VOID RecordStart(WDFDEVICE Device,BUS_CONTEXT *b,ULONG Phase,NTSTATUS Status) {
    DECLARE_CONST_UNICODE_STRING(name,L"AppleCentauriBusStartV1");
    WDFKEY key;ULONG rec[12];uint32_t pad=0;
    (void)ReadPcie(b,CEN_PAD,0,0,4,&pad);
    rec[0]=0x31534243u;rec[1]=Phase;rec[2]=(ULONG)Status;rec[3]=b->Pcie.step;
    rec[4]=b->Pcie.last;rec[5]=b->Pcie.advisory;rec[6]=pad;rec[7]=b->Pcie.lanes;
    rec[8]=(ULONG)b->Provider.Core.phase;rec[9]=(ULONG)b->Provider.Core.error;
    rec[10]=(b->Pcie.clamped?1u:0)|(b->Pcie.link_up?2u:0)|(b->Pcie.failed?4u:0)|(b->InitialDrain?8u:0)|
        (b->Pcie.recovery?16u:0)|(b->Pcie.recovery==2?32u:0)|(b->Pcie.relinked<<6)|(b->ColdAdmitted?256u:0)|
        (b->Interrupt?512u:0)|(b->Pcie.irq_on?1024u:0);
    rec[11]=b->Pcie.pad;
    if(!NT_SUCCESS(WdfDeviceOpenRegistryKey(Device,PLUGPLAY_REGKEY_DEVICE,KEY_READ|KEY_WRITE,
        WDF_NO_OBJECT_ATTRIBUTES,&key)))return;
    (void)WdfRegistryAssignValue(key,&name,REG_BINARY,sizeof(rec),rec);
    {
        DECLARE_CONST_UNICODE_STRING(resetName,L"AppleCentauriBusResetV1");
        ULONG reset[7]={0x3152424eu,b->ResetStep,b->ResetStatus,b->RomRead,b->RomStage,Phase,(ULONG)Status};
        (void)WdfRegistryAssignValue(key,&resetName,REG_BINARY,sizeof(reset),reset);
    }
    if(b->Pcie.snapped) {
        /* Magic CBN1, then cen_pcie.snap[16]: the state that made init recover. */
        DECLARE_CONST_UNICODE_STRING(snapName,L"AppleCentauriBusSnapV1");
        ULONG snap[17];unsigned i;
        snap[0]=0x314e4243u;for(i=0;i<16;i++)snap[i+1]=b->Pcie.snap[i];
        (void)WdfRegistryAssignValue(key,&snapName,REG_BINARY,sizeof(snap),snap);
    }
    if(b->Pcie.relinked) {
        /* Magic CBR1, outcome (1 not offered, 2 failed, 3 relinked), then
         * caps status, caps value, relink status, relink detail from EL2. */
        DECLARE_CONST_UNICODE_STRING(relinkName,L"AppleCentauriBusRelinkV1");
        ULONG relink[6];unsigned i;
        relink[0]=0x31524243u;relink[1]=b->Pcie.relinked;
        for(i=0;i<4;i++)relink[i+2]=b->Pcie.relink_info[i];
        (void)WdfRegistryAssignValue(key,&relinkName,REG_BINARY,sizeof(relink),relink);
    }
    if(Phase==5 || b->Provider.Core.phase==CEN_FAILED) {
        DECLARE_CONST_UNICODE_STRING(bootName,L"AppleCentauriBusBootV1");
        ULONG boot[12];uint32_t v;
        boot[0]=0x31424243u;
        boot[1]=b->Provider.Core.boot_step;
        v=0xffffffffu;(void)ReadCore(b,CEN_BAR,0,0x8000,&v);boot[2]=v;
        v=0xffffffffu;(void)ReadCore(b,CEN_BAR,0,0x8040,&v);boot[3]=v;
        v=0xffffffffu;(void)ReadCore(b,CEN_DART,0,0x100,&v);boot[4]=v;
        v=0xffffffffu;(void)ReadCore(b,CEN_DART,0,0x4000,&v);boot[5]=v;
        v=0xffffffffu;(void)ReadCore(b,CEN_DART,0,0x8000,&v);boot[6]=v;
        v=0xffffffffu;(void)ReadCore(b,CEN_DART,0,0x8008,&v);boot[7]=v;
        v=0xffffffffu;(void)ReadCore(b,CEN_DART,0,0x800c,&v);boot[8]=v;
        v=0xffffffffu;(void)ReadPcie(b,CEN_PORT,0,0x3000,4,&v);boot[9]=v;
        v=0xffffffffu;(void)ReadPcie(b,CEN_PORT,0,0x3004,4,&v);boot[10]=v;
        v=0xffffffffu;(void)ReadPcie(b,CEN_PORT,0,0x3008,4,&v);boot[11]=v;
        (void)WdfRegistryAssignValue(key,&bootName,REG_BINARY,sizeof(boot),boot);
    }
    WdfRegistryClose(key);
}
/* Power saving on the idle N1 link (BUS.md L1-L7): DWORD
 * AppleCentauriBusLinkPower=1 on this device's key, read at every start.
 * Absent or 0 leaves the link as it was. AppleCentauriBusLinkPowerV1 =
 * {CBL1, requested, result (0 on, 1 not offered, -1 failed), CEN_LINK_ bits in
 * force, four capability registers, link control of the root port and of the
 * three functions, L1 substate control 1 and 2 of the root port, then of the
 * endpoint}. A link without power saving is no reason to stop. */
static VOID BusLinkPower(BUS_CONTEXT *b) {
    DECLARE_CONST_UNICODE_STRING(name,L"AppleCentauriBusLinkPower");
    DECLARE_CONST_UNICODE_STRING(recordName,L"AppleCentauriBusLinkPowerV1");
    WDFKEY key;ULONG wanted=0,i;uint32_t rec[16];
    if(!NT_SUCCESS(WdfDeviceOpenRegistryKey(b->Device,PLUGPLAY_REGKEY_DEVICE,KEY_READ|KEY_WRITE,
        WDF_NO_OBJECT_ATTRIBUTES,&key)))return;
    if(!NT_SUCCESS(WdfRegistryQueryULong(key,&name,&wanted)) || wanted!=1)
        (void)WdfRegistryRemoveValue(key,&recordName);
    else {
        for(i=0;i<16;i++)rec[i]=MAXULONG;
        rec[0]=0x314c4243u;rec[1]=wanted;rec[2]=(uint32_t)cen_pcie_link_power(&b->Pcie,1);rec[3]=b->Pcie.link_power;
        for(i=0;i<4;i++)rec[4+i]=b->Pcie.link_caps[i];
        for(i=0;i<4;i++) {
            ULONG f=(i+3)&3;
            if(b->Pcie.link_exp[f])(void)ReadPcie(b,CEN_ECAM,f,b->Pcie.link_exp[f]+0x10u,2,&rec[8+i]);
        }
        for(i=0;i<4;i++) {
            ULONG root=i<2,at=b->Pcie.link_l1ss[root];
            if(at)(void)ReadPcie(b,CEN_ECAM,root?3:0,at+8u+4u*(i&1),4,&rec[12+i]);
        }
        (void)WdfRegistryAssignValue(key,&recordName,REG_BINARY,sizeof(rec),rec);
    }
    WdfRegistryClose(key);
}
/* Teardown trail, written and flushed at every step so the last step before a
 * refused stop/remove or a crash survives it: AppleCentauriBusStopV1 = {CBT1,
 * steps, config references, provider references, core phase, core error,
 * provider last status, Closing | ResourcesHeld << 8 | OwnerHeld << 16, PCIe
 * step and last wait value, abandoned consumer references and leases, then up
 * to 12 (step, status) pairs oldest first}. Steps: 0x01 query stop, 0x02
 * query remove, 0x03 surprise removal, 0x10 D0 exit (status = target state),
 * 0x11 D0 entry queues the reload, 0x12 clamped for D3, 0x13 the reload asks
 * for the restart, 0x14 already queued, 0x15 the N1 kept its power, 0x16 warm
 * D3, 0x17 clamped for standby, 0x18 the end of standby queues the reload,
 * 0x19 standby clamp failed, 0x20 release, 0x21 config references held, 0x22
 * provider stop, 0x23 PCIe quiet (no provider owner), 0x24 released, 0x29 cold
 * handoff preserved, 0x30 prepare after a stop. The reload runs in a work item
 * and marks steps of its own, so a step that queues it is marked first. */
static VOID BusMark(BUS_CONTEXT *b,ULONG Step,NTSTATUS Status) {
    DECLARE_CONST_UNICODE_STRING(name,L"AppleCentauriBusStopV1");
    WDFKEY key;ULONG r[12+24],i,n,count;
    WdfWaitLockAcquire(b->MarkLock,NULL);
    n=++b->StopCount;b->StopTrail[(n-1)%12][0]=Step;b->StopTrail[(n-1)%12][1]=(ULONG)Status;
    r[0]=0x31544243u;r[1]=n;r[2]=(ULONG)InterlockedCompareExchange(&b->ConfigReferences,0,0);
    r[3]=(ULONG)InterlockedCompareExchange(&b->Provider.References,0,0);
    r[4]=(ULONG)b->Provider.Core.phase;r[5]=(ULONG)b->Provider.Core.error;r[6]=(ULONG)b->Provider.LastStatus;
    r[7]=(InterlockedCompareExchange(&b->Closing,0,0)?1u:0)|(b->ResourcesHeld?0x100u:0)|(b->Provider.OwnerHeld?0x10000u:0);
    r[8]=b->Pcie.step;r[9]=b->Pcie.last;r[10]=b->Provider.AbandonedReferences;r[11]=b->Provider.AbandonedLeases;
    count=n<12?n:12;
    for(i=0;i<12;i++){ULONG k=(n-count+i)%12;r[12+2*i]=i<count?b->StopTrail[k][0]:0;r[13+2*i]=i<count?b->StopTrail[k][1]:0;}
    if(!NT_SUCCESS(WdfDeviceOpenRegistryKey(b->Device,PLUGPLAY_REGKEY_DEVICE,KEY_READ|KEY_WRITE,
        WDF_NO_OBJECT_ATTRIBUTES,&key))){WdfWaitLockRelease(b->MarkLock);return;}
    (void)WdfRegistryAssignValue(key,&name,REG_BINARY,sizeof(r),r);
    (void)ZwFlushKey(WdfRegistryWdmGetHandle(key));
    WdfRegistryClose(key);WdfWaitLockRelease(b->MarkLock);
}
/* Recovery requested by a radio consumer (RequestRecovery): restart this
 * device, which removes the radios, quiets the whole N1 (clamp/PERST) and
 * reloads the firmware on the next prepare. At most once per start; restarts
 * after a fault also at most three times per hour. Somebody switching a radio
 * off and on (REUSE) and a wake-up (RESUME) are no faults and spend nothing of
 * that (BUS.md B1-B5). AppleCentauriBusRecoveryV1 = {CBY1, requests, refused,
 * last function, last reason, last outcome (1 restart requested, 2 refused by
 * the hourly limit, 3 already requested this start), then the times of the last
 * four restarts after a fault (100 ns, low|high pairs)}. When the consumer
 * allows it, the firmware
 * crash region is recorded first: AppleCentauriBusCrashV1 = {CBC1, function,
 * reason, region length, captured length, then up to 16 KiB of the region};
 * the region bytes only with the administrator opt-in described below. */
#define BUS_RECOVERY_WINDOW (3600LL*10000000LL)
#define BUS_RECOVERY_LIMIT 3
#define BUS_CRASH_CAPTURE 0x4000u
static VOID BusRecordCrash(BUS_CONTEXT *b,ULONG Function,ULONG Reason) {
    DECLARE_CONST_UNICODE_STRING(name,L"AppleCentauriBusCrashV1");
    DECLARE_CONST_UNICODE_STRING(optInName,L"AppleCentauriBusCaptureCrash");
    const uint8_t *data=NULL;size_t length=0;ULONG captured,*rec,optIn=0;WDFKEY key;int result;
    /* Device keys under Enum are readable by unprivileged accounts, so firmware
     * bytes are recorded only when an administrator opted in for diagnosis
     * (DWORD AppleCentauriBusCaptureCrash=1 on this device's key; clear it
     * afterwards). Without it only the header (lengths, reason) is kept. */
    if(NT_SUCCESS(WdfDeviceOpenRegistryKey(b->Device,PLUGPLAY_REGKEY_DEVICE,KEY_READ,WDF_NO_OBJECT_ATTRIBUTES,&key))) {
        if(!NT_SUCCESS(WdfRegistryQueryULong(key,&optInName,&optIn)))optIn=0;
        WdfRegistryClose(key);
    }
    WdfWaitLockAcquire(b->Lock,NULL);
    result=cen_core_crash(&b->Provider.Core,&data,&length);
    captured=result==CEN_OK && optIn==1?(ULONG)min(length,(size_t)BUS_CRASH_CAPTURE):0;
    rec=ExAllocatePool2(POOL_FLAG_NON_PAGED,5*sizeof(ULONG)+captured,CEN_TAG);
    if(rec) {
        rec[0]=0x31434243u;rec[1]=Function;rec[2]=Reason;rec[3]=result==CEN_OK?(ULONG)length:0;rec[4]=captured;
        if(captured)RtlCopyMemory(rec+5,data,captured);
    }
    WdfWaitLockRelease(b->Lock);
    if(!rec)return;
    if(NT_SUCCESS(WdfDeviceOpenRegistryKey(b->Device,PLUGPLAY_REGKEY_DEVICE,KEY_READ|KEY_WRITE,WDF_NO_OBJECT_ATTRIBUTES,&key))) {
        (void)WdfRegistryAssignValue(key,&name,REG_BINARY,5*sizeof(ULONG)+captured,rec);
        (void)ZwFlushKey(WdfRegistryWdmGetHandle(key));WdfRegistryClose(key);
    }
    ExFreePoolWithTag(rec,CEN_TAG);
}
static VOID BusRecover(PVOID Context,ULONG Function,ULONG Reason,BOOLEAN CaptureCrash) {
    DECLARE_CONST_UNICODE_STRING(name,L"AppleCentauriBusRecoveryV1");
    BUS_CONTEXT *b=Context;WDFKEY key=NULL;ULONG rec[14]={0},length=0,type=0,recent=0,outcome,i;LARGE_INTEGER now;
    BOOLEAN fault=Reason!=CEN_RECOVERY_REUSE && Reason!=CEN_RECOVERY_RESUME;
    if(KeGetCurrentIrql()!=PASSIVE_LEVEL)return;
    KeQuerySystemTimePrecise(&now);
    if(NT_SUCCESS(WdfDeviceOpenRegistryKey(b->Device,PLUGPLAY_REGKEY_DEVICE,KEY_READ|KEY_WRITE,WDF_NO_OBJECT_ATTRIBUTES,&key))) {
        if(!NT_SUCCESS(WdfRegistryQueryValue(key,&name,sizeof(rec),rec,&length,&type)) || type!=REG_BINARY ||
           length!=sizeof(rec) || rec[0]!=0x31594243u)RtlZeroMemory(rec,sizeof(rec));
    }
    rec[0]=0x31594243u;rec[1]++;rec[3]=Function;rec[4]=Reason;
    for(i=0;i<4;i++){LONGLONG t=(LONGLONG)rec[6+2*i]|((LONGLONG)rec[7+2*i]<<32);if(t && now.QuadPart-t<BUS_RECOVERY_WINDOW)recent++;}
    if(InterlockedExchange(&b->RecoveryRequested,1))outcome=3;
    else if(fault && recent>=BUS_RECOVERY_LIMIT) {
        outcome=2;
        (void)InterlockedExchange(&b->RecoveryRequested,0);
    }
    else outcome=1;
    if(outcome!=1)rec[2]++;
    else if(fault){for(i=3;i>0;i--){rec[6+2*i]=rec[4+2*i];rec[7+2*i]=rec[5+2*i];}rec[6]=now.LowPart;rec[7]=(ULONG)now.HighPart;}
    rec[5]=outcome;
    if(key){(void)WdfRegistryAssignValue(key,&name,REG_BINARY,sizeof(rec),rec);(void)ZwFlushKey(WdfRegistryWdmGetHandle(key));WdfRegistryClose(key);}
    if(outcome!=1)return;
    if(CaptureCrash)BusRecordCrash(b,Function,Reason);
    WdfDeviceSetFailed(b->Device,WdfDeviceFailedAttemptRestart);
}
static VOID BusStandbyRegister(PVOID Context,ULONG Function,BOOLEAN (*Quiet)(PVOID,BOOLEAN),PVOID QuietContext) {
    BUS_CONTEXT *b=Context;
    if(!b || Function<1 || Function>2)return;
    WdfWaitLockAcquire(b->StandbyLock,NULL);
    b->StandbyQuiet[Function-1]=Quiet;
    b->StandbyContext[Function-1]=Quiet?QuietContext:NULL;
    WdfWaitLockRelease(b->StandbyLock);
    if(Quiet && !InterlockedCompareExchange(&b->Closing,0,0) && b->StandbyWork)WdfWorkItemEnqueue(b->StandbyWork);
}
/* The line is an edge the port raises for this one function: always ours. */
BOOLEAN BusInterruptIsr(WDFINTERRUPT Interrupt,ULONG MessageId) {
    BUS_CONTEXT *b=BusContext(WdfInterruptGetDevice(Interrupt));UNREFERENCED_PARAMETER(MessageId);
    (void)InterlockedIncrement(&b->Interrupts);
    (void)WdfInterruptQueueDpcForIsr(Interrupt);return TRUE;
}
VOID BusInterruptDpc(WDFINTERRUPT Interrupt,WDFOBJECT Device) {
    BUS_CONTEXT *b=BusContext((WDFDEVICE)Device);KIRQL irql;UNREFERENCED_PARAMETER(Interrupt);
    KeAcquireSpinLock(&b->NotifyLock,&irql);
    if(b->Notify)b->Notify(b->NotifyContext);
    KeReleaseSpinLock(&b->NotifyLock,irql);
}
static NTSTATUS BusInterruptCreate(BUS_CONTEXT *b,PCM_PARTIAL_RESOURCE_DESCRIPTOR Raw,PCM_PARTIAL_RESOURCE_DESCRIPTOR Translated) {
    WDF_INTERRUPT_CONFIG config;WDF_INTERRUPT_CONFIG_INIT(&config,BusInterruptIsr,BusInterruptDpc);
    config.InterruptRaw=Raw;config.InterruptTranslated=Translated;
    return WdfInterruptCreate(b->Device,&config,WDF_NO_OBJECT_ATTRIBUTES,&b->Interrupt);
}
static BOOLEAN BusInterruptRegister(PVOID Context,ULONG Function,VOID (*Notify)(PVOID),PVOID NotifyContext) {
    BUS_CONTEXT *b=Context;KIRQL irql;BOOLEAN taken;
    if(!b || Function!=CEN_ALPHA)return FALSE;
    KeAcquireSpinLock(&b->NotifyLock,&irql);
    taken=Notify && b->Interrupt && b->Pcie.irq_on;
    b->Notify=taken?Notify:NULL;b->NotifyContext=taken?NotifyContext:NULL;
    KeReleaseSpinLock(&b->NotifyLock,irql);return taken;
}
static VOID BusGateCallback(PVOID Context,PVOID Argument1,PVOID Argument2) {
    BUS_CONTEXT *b=Context;APPLE_SOC_SLEEP_GATE *g=Argument2;
    if(!b || !g)return;
    if(Argument1==APPLE_SOC_SLEEP_GATE_ANNOUNCE || Argument1==APPLE_SOC_SLEEP_GATE_QUERY) {
        if(g->Version==APPLE_SOC_SLEEP_GATE_VERSION && g->Size>=APPLE_SOC_SLEEP_GATE_BASE_SIZE) {
            InterlockedExchangePointer((PVOID volatile *)&b->SleepGate,g);
            if(Argument1==APPLE_SOC_SLEEP_GATE_QUERY && b->StandbyWork)
                WdfWorkItemEnqueue(b->StandbyWork);
        }
    } else if(Argument1==APPLE_SOC_SLEEP_GATE_LOOK) {
        if(b->StandbyClamped && !g->EpochActive && b->StandbyWork)
            WdfWorkItemEnqueue(b->StandbyWork);
    }
}
static NTSTATUS BusDisplayStateCallback(
    _In_ LPCGUID SettingGuid,
    _In_reads_bytes_(ValueLength) PVOID Value,
    _In_ ULONG ValueLength,
    _Inout_opt_ PVOID Context)
{
    BUS_CONTEXT *b=Context;LONG off;
    if(!b || !SettingGuid || !Value || ValueLength<sizeof(ULONG))return STATUS_SUCCESS;
    if(!RtlEqualMemory(SettingGuid,&kBusGuidConsoleDisplayState,sizeof(GUID)))return STATUS_SUCCESS;
    off=(*(const ULONG *)Value==0u)?1:0;
    InterlockedExchange(&b->DisplayOff,off);
    if(b->StandbyWork)WdfWorkItemEnqueue(b->StandbyWork);
    return STATUS_SUCCESS;
}
static VOID BusStandbyOpen(BUS_CONTEXT *b) {
    if(!b->SleepGateRegistration) {
        OBJECT_ATTRIBUTES oa;UNICODE_STRING name;APPLE_SOC_SLEEP_GATE *gate=NULL;
        RtlInitUnicodeString(&name,APPLE_SOC_SLEEP_GATE_CALLBACK_NAME);
        InitializeObjectAttributes(&oa,&name,OBJ_CASE_INSENSITIVE|OBJ_PERMANENT|OBJ_KERNEL_HANDLE,NULL,NULL);
        if(NT_SUCCESS(ExCreateCallback(&b->SleepGateObject,&oa,TRUE,TRUE))) {
            b->SleepGateRegistration=ExRegisterCallback(b->SleepGateObject,BusGateCallback,b);
            if(!b->SleepGateRegistration) {
                ObDereferenceObject(b->SleepGateObject);b->SleepGateObject=NULL;
            } else {
                ExNotifyCallback(b->SleepGateObject,APPLE_SOC_SLEEP_GATE_HELLO,&gate);
                if(gate && gate->Version==APPLE_SOC_SLEEP_GATE_VERSION && gate->Size>=APPLE_SOC_SLEEP_GATE_BASE_SIZE)
                    InterlockedExchangePointer((PVOID volatile *)&b->SleepGate,gate);
            }
        }
    }
    if(!b->DisplayStateHandle) {
        if(!NT_SUCCESS(PoRegisterPowerSettingCallback(
                WdfDeviceWdmGetDeviceObject(b->Device),
                &kBusGuidConsoleDisplayState,BusDisplayStateCallback,b,&b->DisplayStateHandle)))
            b->DisplayStateHandle=NULL;
    }
}
static VOID BusStandbyClose(BUS_CONTEXT *b) {
    if(b->DisplayStateHandle) {
        PoUnregisterPowerSettingCallback(b->DisplayStateHandle);
        b->DisplayStateHandle=NULL;
    }
    if(b->SleepGateRegistration) {
        ExUnregisterCallback(b->SleepGateRegistration);
        b->SleepGateRegistration=NULL;
    }
    if(b->SleepGateObject) {
        ObDereferenceObject(b->SleepGateObject);
        b->SleepGateObject=NULL;
    }
    InterlockedExchangePointer((PVOID volatile *)&b->SleepGate,NULL);
}
static VOID BusStandbyWork(WDFWORKITEM Item) {
    BUS_CONTEXT *b=BusContext(WdfWorkItemGetParentObject(Item));
    APPLE_SOC_SLEEP_GATE *g;
    BOOLEAN displayOff,epochActive,missing=FALSE,q0Done=FALSE,q1Done=FALSE;
    BOOLEAN (*q0)(PVOID,BOOLEAN),(*q1)(PVOID,BOOLEAN);
    PVOID c0,c1;int rc;
    WdfWaitLockAcquire(b->StandbyLock,NULL);
    g=(APPLE_SOC_SLEEP_GATE *)InterlockedCompareExchangePointer((PVOID volatile *)&b->SleepGate,NULL,NULL);
    displayOff=InterlockedCompareExchange(&b->DisplayOff,0,0)!=0;
    epochActive=g!=NULL && g->EpochActive!=0 && g->GenerationValid!=0;
    if(b->StandbyClamped) {
        if(!InterlockedCompareExchange(&b->Closing,0,0) && (!displayOff || !epochActive)) {
            if(!InterlockedExchange(&b->ResumeRequested,1) && b->ResumeWork) {
                BusMark(b,0x18,STATUS_SUCCESS);WdfWorkItemEnqueue(b->ResumeWork);
            }
        }
        WdfWaitLockRelease(b->StandbyLock);return;
    }
    if(!displayOff || !epochActive || InterlockedCompareExchange(&b->Closing,0,0) || b->Suspended || !b->ResourcesHeld ||
       !b->Provider.OwnerHeld || b->Provider.Core.phase!=CEN_READY) {
        WdfWaitLockRelease(b->StandbyLock);return;
    }
    q0=b->StandbyQuiet[0];c0=b->StandbyContext[0];
    q1=b->StandbyQuiet[1];c1=b->StandbyContext[1];
    WdfWaitLockAcquire(b->Lock,NULL);
    if((b->Provider.Leases[0].Live && !q0) || (b->Provider.Leases[1].Live && !q1))missing=TRUE;
    WdfWaitLockRelease(b->Lock);
    if(missing){WdfWaitLockRelease(b->StandbyLock);return;}
    if(q0) {
        if(!q0(c0,TRUE)){WdfWaitLockRelease(b->StandbyLock);return;}
        q0Done=TRUE;
    }
    if(q1) {
        if(!q1(c1,TRUE)) {
            if(q0Done)(void)q0(c0,FALSE);
            WdfWaitLockRelease(b->StandbyLock);return;
        }
        q1Done=TRUE;
    }
    displayOff=InterlockedCompareExchange(&b->DisplayOff,0,0)!=0;
    epochActive=g->EpochActive!=0 && g->GenerationValid!=0;
    WdfWaitLockAcquire(b->Lock,NULL);
    if(InterlockedCompareExchange(&b->Closing,0,0) || b->Suspended || !b->ResourcesHeld || !b->Provider.OwnerHeld ||
       b->Provider.Core.phase!=CEN_READY || !displayOff || !epochActive ||
       (b->Provider.Leases[0].Live && !q0Done) ||
       (b->Provider.Leases[1].Live && !q1Done)) {
        WdfWaitLockRelease(b->Lock);
        if(q1Done)(void)q1(c1,FALSE);
        if(q0Done)(void)q0(c0,FALSE);
        WdfWaitLockRelease(b->StandbyLock);return;
    }
    rc=cen_core_standby_quiesce(&b->Provider.Core);
    if(rc==CEN_OK) {
        b->StandbyClamped=TRUE;
        b->Provider.Closing=TRUE;
        BusMark(b,0x17,STATUS_SUCCESS);
        WdfWaitLockRelease(b->Lock);
        if(InterlockedCompareExchange(&b->DisplayOff,0,0)==0 || !g->EpochActive) {
            if(!InterlockedExchange(&b->ResumeRequested,1) && b->ResumeWork) {
                BusMark(b,0x18,STATUS_SUCCESS);WdfWorkItemEnqueue(b->ResumeWork);
            }
        }
    } else {
        BusMark(b,0x19,STATUS_DEVICE_HARDWARE_ERROR);
        WdfWaitLockRelease(b->Lock);
        if(!InterlockedExchange(&b->ResumeRequested,1) && b->ResumeWork)
            WdfWorkItemEnqueue(b->ResumeWork);
    }
    WdfWaitLockRelease(b->StandbyLock);
}
NTSTATUS BusQueryStop(WDFDEVICE Device){
    BUS_CONTEXT *b=BusContext(Device);
    NTSTATUS status=(b->Children[0] || b->Children[1])?STATUS_UNSUCCESSFUL:STATUS_SUCCESS;
    BusMark(b,0x01,status);
    return status;
}
NTSTATUS BusQueryRemove(WDFDEVICE Device){BusMark(BusContext(Device),0x02,STATUS_SUCCESS);return STATUS_SUCCESS;}
VOID BusSurpriseRemoval(WDFDEVICE Device){BusMark(BusContext(Device),0x03,STATUS_SUCCESS);}
NTSTATUS BusPrepare(WDFDEVICE Device,WDFCMRESLIST Raw,WDFCMRESLIST Translated) {
    BUS_CONTEXT *b=BusContext(Device);
    ULONG i,count,memCount=0,phase;
    UINT64 crsBases[6]={0,0,0,0,0,0};
    ULONG crsLens[6]={0,0,0,0,0,0};
    PCM_PARTIAL_RESOURCE_DESCRIPTOR irqRaw=NULL,irq=NULL;
    NTSTATUS status;
    struct cen_pcie_io io={b,ReadPcie,WritePcie,DelayUs,NowUs,Relink};
    struct cen_host host={b,Allocate,Free,ReadCore,WriteCore,Barrier,DelayMs,Quiet,PrepareRadio,Cycle,Authenticate,NowUs};
    struct cen_config config={0,0,CEN_CORE_PROFILE,{0x100,0x101,0x102},0,0x20000000,0};
    if(b->ResourcesHeld || b->Children[0] || b->Children[1])return STATUS_INVALID_DEVICE_STATE;
    /* A completed stop (resources released) may be followed by a new start on
     * the same device object, e.g. a PnP stop/start; it starts clean. */
    if(InterlockedCompareExchange(&b->Closing,0,0)){
        BusMark(b,0x30,STATUS_SUCCESS);
        InterlockedExchange(&b->Closing,FALSE);
        /* Only a completed release can get here. Never reuse stale link,
         * admission or BAR state on a second prepare of the same object. */
        RtlZeroMemory(&b->Pcie,sizeof(b->Pcie));
        b->InitialDrain=FALSE;
        b->ColdAdmitted=FALSE;
        b->Suspended=FALSE;
        b->WarmSuspended=FALSE;
        b->StandbyClamped=FALSE;
        b->ColdHandoffPreserved=FALSE;
        (void)InterlockedExchange(&b->RecoveryRequested,0);
        (void)InterlockedExchange(&b->ResumeRequested,0);
    }
    count=WdfCmResourceListGetCount(Translated);
    if(count<6 || count>24 || WdfCmResourceListGetCount(Raw)!=count)return STATUS_DEVICE_CONFIGURATION_ERROR;
    for(i=0;i<count;i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR raw=WdfCmResourceListGetDescriptor(Raw,i),r=WdfCmResourceListGetDescriptor(Translated,i);
        if(!raw || !r || raw->Type!=r->Type)return STATUS_DEVICE_CONFIGURATION_ERROR;
        /* ACPI private metadata is opaque, not another owned address range. */
        if(r->Type==CmResourceTypeDevicePrivate)continue;
        /* At most one interrupt, and only an edge of our own (BUS.md I1, I2). */
        if(r->Type==CmResourceTypeInterrupt) {
            if(irq || (raw->Flags&3)!=CM_RESOURCE_INTERRUPT_LATCHED || (r->Flags&3)!=CM_RESOURCE_INTERRUPT_LATCHED ||
               raw->ShareDisposition!=CmResourceShareDeviceExclusive ||
               r->ShareDisposition!=CmResourceShareDeviceExclusive)return STATUS_DEVICE_CONFIGURATION_ERROR;
            irqRaw=raw;irq=r;continue;
        }
        if(r->Type!=CmResourceTypeMemory ||
           raw->u.Memory.Start.QuadPart!=r->u.Memory.Start.QuadPart || raw->u.Memory.Length!=r->u.Memory.Length ||
           raw->Flags!=CM_RESOURCE_MEMORY_READ_WRITE || r->Flags!=CM_RESOURCE_MEMORY_READ_WRITE ||
           raw->ShareDisposition!=CmResourceShareDeviceExclusive ||
           r->ShareDisposition!=CmResourceShareDeviceExclusive)return STATUS_DEVICE_CONFIGURATION_ERROR;
        if(memCount>=6u)return STATUS_DEVICE_CONFIGURATION_ERROR;
        crsBases[memCount]=(UINT64)r->u.Memory.Start.QuadPart;
        crsLens[memCount]=r->u.Memory.Length;
        memCount++;
    }
    if(memCount!=6u)return STATUS_DEVICE_CONFIGURATION_ERROR;
    {
        APPLE_CENTAURI_ADT_WINDOWS adtWin;
        uint32_t outChip=0u,outBoard=0u,outIsT8152=0u;
#if defined(_M_ARM64)
        BusReadLiveAdtN1Windows(&adtWin);
#else
        RtlZeroMemory(&adtWin,sizeof(adtWin));
        {
            ULONG adtChip=BusDetectAdtChipId();
            if(adtChip!=0u) {
                adtWin.Valid=1u;
                adtWin.ChipId=adtChip;
                adtWin.IsGen3Apcie=(adtChip==0x8152u)?1u:0u;
                adtWin.HasLiveWindows=0u;
            }
        }
#endif
        if(!AppleCentauriValidateCrsWindows(crsBases,(const uint32_t *)crsLens,memCount,
                                            adtWin.Valid?&adtWin:NULL,
                                            b->WindowBases,&outChip,&outBoard,&outIsT8152))
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        (void)outBoard;
        b->ChipId=outChip;
        b->Pcie.t8152=outIsT8152;
        b->Pcie.t6050=(outChip==0x6050u || outChip==0x6051u)?1u:0u;
        config.chip=outChip;
        if(outIsT8152!=0u)config.profile|=CEN_CORE_PROFILE_GEN3;
    }
    status=LoadFirmware(b);if(!NT_SUCCESS(status)){Unmap(b);return status;}
    config.board=b->BoardId;
    config.fw_rev=FirmwareRevision(b->Firmware,b->FirmwareLength);
    for(i=0;i<5;i++) {PHYSICAL_ADDRESS pa;pa.QuadPart=(int64_t)b->WindowBases[i];b->Mapped[i]=MmMapIoSpaceEx(pa,Sizes[i],PAGE_READWRITE|PAGE_NOCACHE);
        if(!b->Mapped[i]){Unmap(b);return STATUS_INSUFFICIENT_RESOURCES;}}
    b->ResourcesHeld=TRUE;
    /* Pin all transport resources before the first hardware mutation. */
    WdfObjectReference(Device);
    b->ResetStep=b->ResetStatus=0;
    b->RomRead=b->RomStage=UINT32_MAX;
    b->Pcie.reset_held=NULL;
    /* After a SoC sleep (or prior clamp), PERST# is held low and PORT_APPCLK
     * may be off: ask EL2 to relink before cen_pcie_init() touches ECAM. */
    {
        uint32_t pad=0;
        if(ReadPcie(b,CEN_PAD,0,0,4,&pad)==0 && (pad&15u)==2u) {
            uint32_t info[4]={0};
            BOOLEAN unavailable=FALSE;
            int r=TryRelink(b,info,&unavailable);
            if(unavailable && AppleCentauriIsN1CapableChipId(b->ChipId) &&
               AppleCentauriValidateSixWindowGeometry(b->WindowBases)) {
                /* A completed EL2 failure or exhausted budget cannot enter here.
                 * Rely on ADT-validated WindowBases and AppleSmcGpio's own ADT
                 * function-reset check instead of a J813-only MMIO table.
                 * Do not issue a second relink on the same clamped start. */
                io.relink=NULL;
                b->Pcie.reset_held=ResetHeld;
            }
            b->Pcie.relinked=r==0?3u:r>0?1u:2u;
            for(i=0;i<4;i++)b->Pcie.relink_info[i]=info[i];
        }
    }
    /* Without an interrupt object the radio polls, as on firmware without the line. */
    b->Pcie.irq=irq && NT_SUCCESS(BusInterruptCreate(b,irqRaw,irq))?CEN_ALPHA:0;
    if(cen_pcie_init(&b->Pcie,&io)){phase=1;status=STATUS_DEVICE_HARDWARE_ERROR;}
    else if(MapBar(b,0)){phase=2;status=STATUS_DEVICE_HARDWARE_ERROR;}
    else {
        uint32_t stage=UINT32_MAX;
        b->RomRead=(ULONG)ReadCore(b,CEN_BAR,0,0x8000,&stage);
        b->RomStage=stage;
        if(b->RomRead || stage!=0 || (b->ResetStep==4 && cen_pcie_cold(&b->Pcie))) {
            phase=3;status=STATUS_DEVICE_NOT_READY;
        }
        else {
            phase=4;status=CenPlatformProviderInitialize(&b->Provider,Device,b->Lock,&host,&config);
            b->Provider.Recover=BusRecover;b->Provider.RecoverContext=b;
            b->Provider.Standby=BusStandbyRegister;b->Provider.StandbyContext=b;
            b->Provider.Interrupt=BusInterruptRegister;b->Provider.InterruptContext=b;
            if(NT_SUCCESS(status)){phase=5;status=CenPlatformProviderBoot(&b->Provider,b->Firmware,b->FirmwareLength);}
            if(NT_SUCCESS(status)){phase=6;status=MakeChildren(b);}
            /* The firmware runs and no radio uses the link yet (BUS.md L1). */
            if(NT_SUCCESS(status)){phase=0;BusLinkPower(b);BusStandbyOpen(b);}
        }
    }
    RecordStart(Device,b,phase,status);
    return status;
}
NTSTATUS BusRelease(WDFDEVICE Device,WDFCMRESLIST Resources) {
    BUS_CONTEXT *b=BusContext(Device);NTSTATUS status;KIRQL irql;UNREFERENCED_PARAMETER(Resources);InterlockedExchange(&b->Closing,TRUE);
    KeAcquireSpinLock(&b->NotifyLock,&irql);
    b->Interrupt=NULL;b->Notify=NULL;
    KeReleaseSpinLock(&b->NotifyLock,irql);
    BusStandbyClose(b);
    if(b->StandbyWork)WdfWorkItemFlush(b->StandbyWork);
    if(b->ResumeWork)WdfWorkItemFlush(b->ResumeWork);
    WdfWaitLockAcquire(b->StandbyLock,NULL);
    b->StandbyQuiet[0]=b->StandbyQuiet[1]=NULL;
    b->StandbyContext[0]=b->StandbyContext[1]=NULL;
    WdfWaitLockRelease(b->StandbyLock);
    BusMark(b,0x20,STATUS_SUCCESS);
    if(!b->ResourcesHeld){Unmap(b);BusMark(b,0x24,STATUS_SUCCESS);return STATUS_SUCCESS;}
    if(InterlockedCompareExchange(&b->ConfigReferences,0,0)){BusMark(b,0x21,STATUS_DEVICE_BUSY);return STATUS_DEVICE_BUSY;}
    if(!b->Provider.OwnerHeld) {
        status=cen_pcie_quiet(&b->Pcie,-1)?STATUS_DEVICE_HARDWARE_ERROR:STATUS_SUCCESS;
        BusMark(b,0x23,status);if(!NT_SUCCESS(status))return status;
    } else {
        status=CenPlatformProviderStop(&b->Provider);BusMark(b,0x22,status);if(!NT_SUCCESS(status))return status;
    }
    if(b->StandbyClamped && !b->ColdHandoffPreserved && !BusLiveColdHandoff(b)) {
        /* GPIO0 is always clocked: ensure PERST# remains asserted without touching PORT/ECAM. */
        uint32_t pad=0;
        if(ReadPcie(b,CEN_PAD,0,0,4,&pad)==0)
            (void)WritePcie(b,CEN_PAD,0,0,4,(pad&~15u)|2u);
    }
    Unmap(b);WdfObjectDereference(Device);BusMark(b,0x24,STATUS_SUCCESS);return STATUS_SUCCESS;
}
/* Sleep and hibernation (BUS.md S1-S9). The radios enter D3 first and quiet
 * their functions but keep their leases and pages, so D3 here never frees the
 * core (S1). It clamps the whole N1 the way release does, which stops the
 * Control firmware's DMA before the hibernation image is written (S4). A radio
 * stopped on its own leaves the core quarantined, not idle: clamp then too. The
 * firmware cannot start a function twice on one load (S2), so D0 after that
 * D3, warm or cold, reloads it the only way there is: this device restarts,
 * which re-runs prepare (relink included, S7) and enumerates both radios
 * again. The restart is queued from a work item (S6) and does not count
 * against the crash-recovery budget (S5). */
static BOOLEAN BusHardwarePowerLost(BUS_CONTEXT *b) {
    uint32_t vidDid=0u,cmd=0u,stage=0u;
    /* In reset or without a link nothing behind the port may be read (S3). */
    if(b->Pcie.clamped || !b->Pcie.link_up)return TRUE;
    if(ReadPcie(b,CEN_ECAM,0,0,4,&vidDid)!=0 || (vidDid&0xffffu)!=0x106bu)return TRUE;
    if(ReadPcie(b,CEN_ECAM,0,4,2,&cmd)!=0 || (cmd&0x6u)!=0x6u)return TRUE;
    if(ReadCore(b,CEN_BAR,0,0x8000,&stage)!=0 || stage==0u || stage==0xffffffffu)return TRUE;
    return FALSE;
}
static VOID BusResumeRestart(WDFWORKITEM Item) {
    BUS_CONTEXT *b=BusContext(WdfWorkItemGetParentObject(Item));
    BusMark(b,0x13,STATUS_SUCCESS);
    if(InterlockedCompareExchange(&b->Closing,0,0))return; /* Already on its way out: no restart on top of that. */
    WdfDeviceSetFailed(b->Device,WdfDeviceFailedAttemptRestart);
}
NTSTATUS BusD0Entry(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Previous) {
    BUS_CONTEXT *b=BusContext(Device);
    BOOLEAN needReload=FALSE;
    if(b->Suspended || b->StandbyClamped) {
        b->Suspended=FALSE;b->WarmSuspended=FALSE;needReload=TRUE;
    } else if(b->WarmSuspended) {
        b->WarmSuspended=FALSE;
        WdfWaitLockAcquire(b->Lock,NULL);
        needReload=BusHardwarePowerLost(b);
        WdfWaitLockRelease(b->Lock);
        if(!needReload) {
            BusMark(b,0x15,(NTSTATUS)Previous);
            return STATUS_SUCCESS;
        }
    }
    if(needReload) {
        /* Quiet any warm-suspended radios before they enter D0 so they never
         * read a power-lost or clamped endpoint BAR (BUS.md S3). */
        WdfWaitLockAcquire(b->StandbyLock,NULL);
        if(b->StandbyQuiet[0])(void)b->StandbyQuiet[0](b->StandbyContext[0],TRUE);
        if(b->StandbyQuiet[1])(void)b->StandbyQuiet[1](b->StandbyContext[1],TRUE);
        WdfWaitLockRelease(b->StandbyLock);
        /* No new leases and no consumer recovery calls on this load. */
        WdfWaitLockAcquire(b->Lock,NULL);b->Provider.Closing=TRUE;WdfWaitLockRelease(b->Lock);
        if(!InterlockedExchange(&b->ResumeRequested,1) && b->ResumeWork) {
            BusMark(b,0x11,(NTSTATUS)Previous);WdfWorkItemEnqueue(b->ResumeWork);
        } else BusMark(b,0x14,(NTSTATUS)Previous);
        return STATUS_SUCCESS;
    }
    /* S8: a start that never reached READY has nothing to reload. */
    return !InterlockedCompareExchange(&b->Closing,0,0) && b->Provider.Core.phase==CEN_READY?STATUS_SUCCESS:STATUS_DEVICE_NOT_READY;
}
NTSTATUS BusD0Exit(WDFDEVICE Device,WDF_POWER_DEVICE_STATE Target) {
    BUS_CONTEXT *b=BusContext(Device);NTSTATUS status;
    BusMark(b,0x10,(NTSTATUS)Target);
    if(Target==WdfPowerDeviceD3Final) {
        InterlockedExchange(&b->Closing,TRUE);
    } else if(b->ResourcesHeld && !InterlockedCompareExchange(&b->Closing,0,0) && b->Provider.OwnerHeld &&
              (b->Provider.Core.phase==CEN_READY || b->Provider.Core.phase==CEN_FAILED)) {
        if(WdfDeviceGetSystemPowerAction(Device)==PowerActionHibernate ||
           WdfDeviceGetSystemPowerAction(Device)==PowerActionShutdownOff) {
            WdfWaitLockAcquire(b->Lock,NULL);
            status=b->StandbyClamped?STATUS_SUCCESS:(Quiet(b,-1)?STATUS_DEVICE_HARDWARE_ERROR:STATUS_SUCCESS);
            WdfWaitLockRelease(b->Lock);
            /* S9: a failed clamp still reloads on D0; release retries the drain. */
            b->Suspended=TRUE;b->WarmSuspended=FALSE;BusMark(b,0x12,status);
        } else {
            /* Warm S0ix / Modern Standby: keep N1 alive; BusD0Entry probes liveness.
             * With one radio stopped the core is failed, but the other one runs (S10). */
            b->WarmSuspended=TRUE;BusMark(b,0x16,STATUS_SUCCESS);
        }
    }
    return STATUS_SUCCESS;
}
NTSTATUS BusAdd(WDFDRIVER Driver,PWDFDEVICE_INIT Init) {
    WDF_OBJECT_ATTRIBUTES a;WDF_PNPPOWER_EVENT_CALLBACKS pnp;WDFDEVICE device;BUS_CONTEXT *b;NTSTATUS status;
    UNREFERENCED_PARAMETER(Driver);WdfDeviceInitSetDeviceType(Init,FILE_DEVICE_BUS_EXTENDER);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);pnp.EvtDevicePrepareHardware=BusPrepare;pnp.EvtDeviceReleaseHardware=BusRelease;
    pnp.EvtDeviceD0Entry=BusD0Entry;pnp.EvtDeviceD0Exit=BusD0Exit;pnp.EvtDeviceQueryStop=BusQueryStop;
    pnp.EvtDeviceQueryRemove=BusQueryRemove;pnp.EvtDeviceSurpriseRemoval=BusSurpriseRemoval;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init,&pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a,BUS_CONTEXT);a.ExecutionLevel=WdfExecutionLevelPassive;
    status=WdfDeviceCreate(&Init,&a,&device);if(!NT_SUCCESS(status))return status;b=BusContext(device);b->Device=device;
    KeInitializeSpinLock(&b->NotifyLock);
    {
        WDF_WORKITEM_CONFIG work;WDF_WORKITEM_CONFIG_INIT(&work,BusResumeRestart);
        WDF_OBJECT_ATTRIBUTES_INIT(&a);a.ParentObject=device;
        status=WdfWorkItemCreate(&work,&a,&b->ResumeWork);if(!NT_SUCCESS(status))return status;
        WDF_WORKITEM_CONFIG_INIT(&work,BusStandbyWork);
        WDF_OBJECT_ATTRIBUTES_INIT(&a);a.ParentObject=device;
        status=WdfWorkItemCreate(&work,&a,&b->StandbyWork);if(!NT_SUCCESS(status))return status;
    }
    WDF_OBJECT_ATTRIBUTES_INIT(&a);a.ParentObject=device;
    status=WdfWaitLockCreate(&a,&b->StandbyLock);if(!NT_SUCCESS(status))return status;
    status=WdfWaitLockCreate(&a,&b->MarkLock);if(!NT_SUCCESS(status))return status;
    WDF_OBJECT_ATTRIBUTES_INIT(&a);a.ParentObject=device;return WdfWaitLockCreate(&a,&b->Lock);
}
NTSTATUS DriverEntry(PDRIVER_OBJECT Driver,PUNICODE_STRING Registry) {
    WDF_DRIVER_CONFIG config;
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    WDF_DRIVER_CONFIG_INIT(&config,BusAdd);
    return WdfDriverCreate(Driver,Registry,WDF_NO_OBJECT_ATTRIBUTES,&config,WDF_NO_HANDLE);
}
