/* SPDX-License-Identifier: MIT */
#define CEN_FILE_ID 5
#include "CentauriWifi.h"

/* Password hand-over for a firmware-run handshake. The driver asks, the helper
 * service answers: a question leaves the driver only while Windows' connect
 * task is running, and the answer lives in W->Credential.Answer only until that
 * task is over. Nothing here logs, records or copies a byte of it elsewhere. */

/* How long a connect waits for a helper to take the question (at boot Windows
 * can connect before the service is up) and then for its answer. Other WiFiCx
 * requests wait behind the connect, so the sum stays below 10 s. */
#define WIFI_CREDENTIAL_TAKE_MS 4000u
#define WIFI_CREDENTIAL_ANSWER_MS 5000u

NTSTATUS WifiCredentialInitialize(WIFI_DEVICE *W) {
    WDF_IO_QUEUE_CONFIG config;
    WDF_IO_QUEUE_CONFIG_INIT(&config, WdfIoQueueDispatchManual);
    config.PowerManaged = WdfFalse;
    return WdfIoQueueCreate(W->Bus.Device, &config, WDF_NO_OBJECT_ATTRIBUTES, &W->Credential.Waiters);
}
/* Bus.Lock held. */
VOID WifiCredentialWipe(WIFI_DEVICE *W) {
    W->Credential.Phase = CenCredentialIdle;
    RtlSecureZeroMemory(&W->Credential.Answer, sizeof(W->Credential.Answer));
}
static NTSTATUS WifiCredentialSet(WIFI_DEVICE *W, WDFREQUEST Request) {
    WIFI_CREDENTIAL_STATE *c = &W->Credential;
    CEN_WIFI_CREDENTIAL *answer;
    PVOID input;
    SIZE_T size;
    NTSTATUS status = WdfRequestRetrieveInputBuffer(Request, 1, &input, &size);
    if (!NT_SUCCESS(status)) return status;
    answer = input;
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    if (size != sizeof(*answer) || answer->Version != CEN_WIFI_CREDENTIAL_VERSION ||
        answer->PasswordLength > CEN_WIFI_PASSWORD_MAX || answer->HavePmk > 1u ||
        (!answer->Status && !answer->PasswordLength && !answer->HavePmk))
        status = STATUS_INVALID_PARAMETER;
    else if (c->Phase != CenCredentialDelivered || answer->RequestId != c->Requests)
        status = STATUS_INVALID_DEVICE_STATE;
    if (NT_SUCCESS(status)) {
        c->HelperStatus = answer->Status;
        c->Answer = *answer;
        c->Phase = CenCredentialAnswered;
        ++c->Answered;
    } else {
        ++c->Refused;
    }
    WdfWaitLockRelease(W->Bus.Lock);
    RtlSecureZeroMemory(input, size); /* accepted or not */
    return status;
}
BOOLEAN WifiCredentialControl(WIFI_DEVICE *W, WDFREQUEST Request, ULONG Code) {
    PVOID output;
    SIZE_T size;
    NTSTATUS status;
    if (!W->Tune.FirmwareHandshake || !W->Credential.Waiters) return FALSE;
    if (Code == IOCTL_CEN_WIFI_CREDENTIAL_WAIT) {
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(CEN_WIFI_CREDENTIAL_REQUEST), &output, &size);
        if (NT_SUCCESS(status) && InterlockedCompareExchange(&W->Stopping, 0, 0)) status = STATUS_DEVICE_NOT_READY;
        if (NT_SUCCESS(status)) status = WdfRequestForwardToIoQueue(Request, W->Credential.Waiters);
        if (NT_SUCCESS(status)) {
            /* Pending until a connect needs it, unless release emptied the
             * queue between the check above and here. */
            if (InterlockedCompareExchange(&W->Stopping, 0, 0)) WifiCredentialStop(W);
            return TRUE;
        }
    } else if (Code == IOCTL_CEN_WIFI_CREDENTIAL_SET) {
        status = WifiCredentialSet(W, Request);
    } else {
        return FALSE;
    }
    WdfRequestCompleteWithInformation(Request, status, 0);
    return TRUE;
}
NTSTATUS WifiCredentialFetch(WIFI_DEVICE *W, const UCHAR *Ssid, UCHAR SsidLength) {
    WIFI_CREDENTIAL_STATE *c = &W->Credential;
    CEN_WIFI_CREDENTIAL_REQUEST question;
    UINT64 deadline = CenNow() + WIFI_CREDENTIAL_TAKE_MS;
    NTSTATUS status = STATUS_PENDING;
    if (!SsidLength || SsidLength > sizeof(question.Ssid) || !c->Waiters) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(&question, sizeof(question));
    question.Version = CEN_WIFI_CREDENTIAL_VERSION;
    question.SsidLength = SsidLength;
    RtlCopyMemory(question.Ssid, Ssid, SsidLength);
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    WifiCredentialWipe(W);
    question.RequestId = ++c->Requests;
    c->Phase = CenCredentialWanted;
    WdfWaitLockRelease(W->Bus.Lock);
    while (status == STATUS_PENDING) {
        WDFREQUEST waiter = NULL;
        WdfWaitLockAcquire(W->Bus.Lock, NULL);
        if (InterlockedCompareExchange(&W->Stopping, 0, 0) || InterlockedCompareExchange(&W->JoinCancel, 0, 0) ||
            W->Cx.ConnectAbort) {
            status = STATUS_CANCELLED;
        } else if (c->Phase == CenCredentialAnswered) {
            status = c->Answer.Status ? STATUS_NOT_FOUND : STATUS_SUCCESS;
        } else if (c->Phase == CenCredentialWanted &&
                   NT_SUCCESS(WdfIoQueueRetrieveNextRequest(c->Waiters, &waiter))) {
            c->Phase = CenCredentialDelivered;
            ++c->Delivered;
            deadline = CenNow() + WIFI_CREDENTIAL_ANSWER_MS;
        } else if (CenNow() >= deadline) {
            status = STATUS_IO_TIMEOUT;
            ++c->Timeouts;
        }
        if (status != STATUS_PENDING) {
            c->LastStatus = status;
            if (!NT_SUCCESS(status)) WifiCredentialWipe(W);
        }
        WdfWaitLockRelease(W->Bus.Lock);
        if (waiter) {
            PVOID output;
            SIZE_T size;
            NTSTATUS copied = WdfRequestRetrieveOutputBuffer(waiter, sizeof(question), &output, &size);
            if (NT_SUCCESS(copied)) RtlCopyMemory(output, &question, sizeof(question));
            WdfRequestCompleteWithInformation(waiter, copied, NT_SUCCESS(copied) ? sizeof(question) : 0);
        }
        if (status == STATUS_PENDING) CenDelay(5);
    }
    return status;
}
VOID WifiCredentialStop(WIFI_DEVICE *W) {
    WDFREQUEST waiter;
    if (!W->Credential.Waiters) return;
    /* W->Stopping is set: WifiCredentialControl adds no WAIT behind this, or
     * calls here itself for one that was already on its way. */
    while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(W->Credential.Waiters, &waiter)))
        WdfRequestCompleteWithInformation(waiter, STATUS_NO_SUCH_DEVICE, 0);
}
/* AppleCentauriWifiCredentialV1, after each firmware-run connect: {CWK1,
 * questions asked, taken by a helper, answers accepted, answers refused,
 * timeouts, status of the last question, Win32 error of the last answer,
 * firmware key management of the last join (8 SAE, 6 PSK-SHA256, 4 PSK), ports
 * opened on the firmware's handshake}. Counts and codes only. */
C_ASSERT(WIFI_CREDENTIAL_RECORD == 10);
VOID WifiCredentialRecord(WIFI_DEVICE *W) {
    DECLARE_CONST_UNICODE_STRING(name, L"AppleCentauriWifiCredentialV1");
    const WIFI_CREDENTIAL_STATE *c = &W->Credential;
    ULONG r[WIFI_CREDENTIAL_RECORD], n = 0;
    PAGED_CODE();
    WdfWaitLockAcquire(W->Bus.Lock, NULL);
    r[n++] = 0x314b5743u;
    r[n++] = c->Requests; r[n++] = c->Delivered; r[n++] = c->Answered; r[n++] = c->Refused; r[n++] = c->Timeouts;
    r[n++] = (ULONG)c->LastStatus; r[n++] = c->HelperStatus; r[n++] = c->FirmwareAkm; r[n++] = c->PortOpens;
    WdfWaitLockRelease(W->Bus.Lock);
    WifiRecordValues(W->Bus.Device, &name, r, n);
}
