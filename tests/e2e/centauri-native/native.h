/* SPDX-License-Identifier: MIT */
/* Rig-internal interface between the firmware/device model (native-radio.c),
 * the Windows-side model (native-os.cpp) and the scenarios (native-replay.cpp).
 * Nothing here is driver code; the driver is compiled unmodified. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------ reporting */
VOID ReplayPrint(const char *Text);
VOID ReplayPrintHex32(ULONG Value);
VOID ReplayHex(const char *Name, const UCHAR *Data, ULONG Size);
/* Id is the FAILURE-MODES.md entry list ("B1,C1") or "infra". */
VOID ReplayCheck(const char *Id, BOOLEAN Condition, const char *Name);
VOID ReplayNote(const char *Text);
VOID ReplayExit(void);
VOID ReplayFatal(const char *Text);
ULONGLONG ReplayStackPointer(void);
VOID ReplayStackWipe(ULONGLONG Bytes);
VOID ReplayCallDeep(VOID (*Function)(PVOID), PVOID Argument);

/* ---------------------------------------------------------- pool model */
VOID PoolReset(void);
ULONG PoolLive(void);
ULONG PoolBadFrees(void);
const UCHAR *PoolBase(void);
SIZE_T PoolUsed(void);

/* ----------------------------------------------------- firmware model */
#define FW_NONE (-1)
typedef struct _FW_EVENT {
    ULONG AtMs;          /* after the 131072 command is seen */
    ULONG Id;            /* 0x80000000 complete, 0x80000001 association, 0x80000003/4 disconnect */
    USHORT Status;
    const UCHAR *Rx;     /* optional data frame delivered in the same firmware pass */
    ULONG RxLength;
} FW_EVENT;
typedef struct _FW_CONNECT_SCRIPT {
    LONG Reply;          /* reply status to 131072, FW_NONE = never replied */
    ULONG EventCount;
    FW_EVENT Events[6];
} FW_CONNECT_SCRIPT;
typedef struct _FW_COMMAND {
    ULONG Id;
    USHORT Sequence, Size;  /* Size includes the 24-byte ACI header */
    ULONGLONG Time;
    BOOLEAN ScanActive;     /* a firmware scan was running when the command arrived */
    UCHAR Bytes[2048];
} FW_COMMAND;
typedef struct _FW_TX {
    USHORT Ring, Slot, Cookie;
    ULONG Length;
    BOOLEAN Valid;
    ULONGLONG Time;
    UCHAR Descriptor[32];
    UCHAR Bytes[2048];
} FW_TX;
typedef struct _FW_RING_OPEN {
    UCHAR Kind;          /* 1 transfer, 2 completion */
    USHORT Id;
    ULONG Offset;
    USHORT Length;
} FW_RING_OPEN;
typedef struct _FW_AP {
    UCHAR Bssid[6];
    UCHAR Channel;
    UCHAR SsidLength;
    UCHAR Ssid[32];
    BOOLEAN Rsn;         /* RSN IE with CCMP and the Akms below */
    USHORT RsnCapabilities;
    BOOLEAN Probe;
    UCHAR Akms;          /* FW_AP_*; 0 = PSK */
    BOOLEAN RsnTail;     /* PMKID count 0 and a BIP group management cipher behind the capabilities */
    BOOLEAN Vendor;      /* a vendor element behind the RSN element */
} FW_AP;
#define FW_AP_PSK 1u
#define FW_AP_SAE 2u
#define FW_AP_PSK256 4u

/* Called at the end of every firmware step (from CenDelay inside the driver or
 * from the Windows pump): lets a scenario act "from another thread" while the
 * driver's worker is blocked in a firmware wait. */
extern VOID (*FwTickHook)(ULONGLONG Now);
VOID FwReset(void);
struct _WIFI_DEVICE *FwDevice(void);
VOID FwBind(PVOID Device, PVOID Lock, PVOID Timer);
NTSTATUS FwRadioStart(void);
VOID FwStep(void);
VOID FwAdvance(ULONG Ms);
ULONGLONG FwNow(void);
VOID FwSetAps(const FW_AP *Aps, ULONG Count);
VOID FwSetConnectScript(const FW_CONNECT_SCRIPT *Script);
VOID FwSetReply(ULONG Command, LONG Status);
VOID FwSetReplyPayload(ULONG Command, const UCHAR *Payload, ULONG Size);
VOID FwQueueRxBad(ULONG DelayMs);
VOID FwSetDisconnect(LONG ReplyStatus, ULONG EventId);
VOID FwQueueEvent(ULONG DelayMs, ULONG Id, USHORT Status);
VOID FwQueueRx(ULONG DelayMs, const UCHAR *Frame, ULONG Length, ULONG Padding, BOOLEAN Bit24);
VOID FwSetTxHold(USHORT Ring, BOOLEAN Hold);
VOID FwSetTxStatus(USHORT Ring, UCHAR Status);
VOID FwSetTxSilent(USHORT Ring, BOOLEAN Silent);
VOID FwSetExec(ULONG Value);
ULONG FwCommandCount(void);
const FW_COMMAND *FwCommand(ULONG Index);
ULONG FwCountCommand(ULONG Id);
LONG FwFindCommand(ULONG Id, ULONG From);
ULONG FwTxCount(void);
const FW_TX *FwTx(ULONG Index);
ULONG FwRingOpenCount(void);
const FW_RING_OPEN *FwRingOpen(ULONG Index);
ULONG FwRecoveryRequests(void);
BOOLEAN FwRecoveryCapture(void);
ULONG FwQuiesceCalls(void);
ULONG FwModelErrors(void);
ULONG FwRxNoBuffer(void);
ULONG FwPendingItems(void);
BOOLEAN FwScanActiveInFirmware(void);
ULONG FwScanStartTime(void);
const UCHAR *FwWindow(void);
SIZE_T FwWindowSize(void);
const UCHAR *FwDeviceBytes(void);
SIZE_T FwDeviceSize(void);
/* Driver-state probes used only for infrastructure checks and reporting. */
BOOLEAN FwFaulted(void);
BOOLEAN FwReady(void);
VOID FwSetReady(BOOLEAN Ready);
VOID FwSetStopping(LONG Stopping);
ULONG FwControlDoorbells(void);
ULONG FwDataDoorbells(void);
/* Interrupts: On before FwBind gives the bus an interrupt interface. The model
 * raises one whenever it wrote a completion ring, unless the line is Muted. */
VOID FwSetInterrupts(BOOLEAN On);
VOID FwMuteInterrupts(BOOLEAN Mute);
VOID FwInterruptStart(void);
BOOLEAN FwInterruptRegistered(void);
VOID FwSetInterruptUnregisterHook(VOID (*Hook)(VOID (*Notify)(PVOID Context), PVOID Context));
VOID FwFireInterruptNow(void);
VOID FwSetDisplayOff(LONG Off);
VOID FwSetDataTimer(PVOID Timer);
typedef struct _FW_IRQ { BOOLEAN Taken, Live, Off; ULONG Count, Polls, DataPasses, Late, Missed; } FW_IRQ;
VOID FwIrq(FW_IRQ *I);

/* -------------------------------------------------------- Windows model */
typedef struct _OS_REQUEST {
    ULONG Magic;
    USHORT MessageId;
    UCHAR *Buffer;
    ULONG In, Out, Capacity;
    BOOLEAN Completed;
    ULONG Completions;
    NTSTATUS Status;
    ULONG Written, Needed;
    ULONG CompleteSeq;
    UCHAR M3[16];
} OS_REQUEST;
typedef struct _OS_INDICATION {
    USHORT Id;
    ULONG Length;
    ULONG Seq;
    ULONGLONG Time;
    BOOLEAN LockHeld;
    UCHAR Bytes[4096];
} OS_INDICATION;
typedef struct _OS_RECORD {
    char Name[64];
    ULONG Type, Length, Seq;
    BOOLEAN LockHeld, Raised;
    UCHAR Bytes[512];
} OS_RECORD;
typedef struct _OS_RX {
    ULONG Length;
    ULONG IndicationsBefore;   /* indications sent before this frame reached Windows */
    BOOLEAN Ignore;
    UCHAR Bytes[2048];
} OS_RX;
typedef struct _OS_TX_RETURN {
    ULONG Token;
    BOOLEAN Ignore;
} OS_TX_RETURN;

/* The next boots have a bus with interrupts: timers get due times (in steps of
 * 250 us) and packet queues run only after a notification, a submitted packet
 * or posted buffers, then arm their notification and sleep. */
VOID OsSetInterrupts(BOOLEAN On);
/* The bus calls the driver at DISPATCH_LEVEL. */
VOID OsInterrupt(VOID (*Notify)(PVOID Context), PVOID Context);
/* Called between a queue's last advance without progress and its arming, and
 * when the driver notifies a queue. */
extern VOID (*OsArmHook)(BOOLEAN Receive);
extern VOID (*OsNotifyHook)(BOOLEAN Receive);
ULONG OsAdvances(BOOLEAN Receive);
VOID OsBoot(void);
PVOID OsDevice(void);
NTSTATUS OsCreateAdapterAndQueues(void);
VOID OsStartQueues(void);
VOID OsArmTimer(void);
BOOLEAN OsTimerArmed(void);
VOID OsPump(ULONG Ms);
BOOLEAN OsPumpUntilIndication(USHORT Id, ULONG FromIndex, ULONG MaxMs);
VOID OsRunWorker(void);
OS_REQUEST *OsSend(USHORT MessageId, const UCHAR *Message, ULONG Length);
ULONG OsIndicationCount(void);
const OS_INDICATION *OsIndication(ULONG Index);
LONG OsFindIndication(USHORT Id, ULONG From);
ULONG OsCountIndication(USHORT Id);
ULONG OsRecordCount(void);
const OS_RECORD *OsRecord(ULONG Index);
const OS_RECORD *OsLastRecord(const char *Name);
ULONG OsCountRecord(const char *Name);
ULONG OsRecordViolations(void);  /* written while a wait lock was held or at raised IRQL */
BOOLEAN OsRecordShapesFixed(char *BadName, ULONG BadNameSize);
ULONG OsTxSubmit(const UCHAR *Frame, ULONG Length);
VOID OsAdvanceQueues(void);
VOID OsAdvanceTx(void);
/* Code run from a hook executes as a separate Windows thread: wait-lock
 * ownership and registry lock checks are per thread. */
VOID OsEnterThread(void);
VOID OsLeaveThread(void);
typedef struct _OS_CAPS {
    BOOLEAN Station, Device;
    ULONG MfpCapable, HostFips, MulticastMgmt, Unicast, Multicast;
    ULONG Pairs[16][2];          /* unicast then multicast (auth, cipher) */
    ULONG FastTransition, Sae, ExemptionListSize, KeyMappingTableSize, DefaultKeyTableSize;
} OS_CAPS;
VOID OsCaps(OS_CAPS *Caps);
ULONG OsRunRecordViolations(char *FirstName, ULONG Size);
ULONG OsTxReturnCount(void);
const OS_TX_RETURN *OsTxReturn(ULONG Index);
ULONG OsRxCount(void);
const OS_RX *OsRx(ULONG Index);
VOID OsSetRxPosting(BOOLEAN Post);
VOID OsStopQueues(void);
VOID OsTeardown(void);
VOID OsAdapterDeleted(void);
ULONG OsLinkStates(ULONG *LastState);
VOID OsLinkSpeeds(ULONG64 *Tx, ULONG64 *Rx);
ULONG OsStoppedQueueTouches(void);
ULONG OsDeletedObjectTouches(void);
ULONG OsShimErrors(void);
ULONG OsLiveMemoryObjects(void);
ULONG OsOpenKeys(void);
/* Called (when set) from inside WifiDeviceReceiveIndication before the
 * indication is logged; lets a scenario act exactly when Windows learns of
 * the association. */
extern VOID (*OsIndicationHook)(USHORT Id, const UCHAR *Message, ULONG Length);
NTSTATUS OsIoctl(ULONG Code, PVOID In, ULONG InLength, PVOID Out, ULONG OutLength, ULONG_PTR *Information);
/* The same without waiting: the driver may keep the request. The buffers must
 * live until it is completed. */
typedef struct _OS_IO {
    BOOLEAN Completed;
    NTSTATUS Status;
    ULONG_PTR Information;
} OS_IO;
const OS_IO *OsIoctlStart(ULONG Code, PVOID In, ULONG InLength, PVOID Out, ULONG OutLength);
ULONG OsPendingIo(void);
BOOLEAN OsManualQueuePowerManaged(void);
/* One DWORD in the device's registry key, read by the next OsBoot; NULL: none. */
VOID OsSetRegistryValue(const char *Name, ULONG Value);
ULONG OsWorkerRuns(void);

#ifdef __cplusplus
}
#endif
