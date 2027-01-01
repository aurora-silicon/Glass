/* SPDX-License-Identifier: MIT */
/* Windows, the driver and the saved profiles around the production
 * CentauriWifiHelper.c, which is entered through its service entry point.
 *   helper-replay <scenario>
 * The service runs on its own thread, as under the service controller; the
 * main thread plays Windows. Every call's arguments are checked here. The
 * failure model is in centauri-helper.py. */
#include "centauri-helper-host.h"
#include "../../drivers/AppleCentauriWifi/CentauriWifiIoctl.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
VOID WINAPI CentauriWifiHelperEntry(VOID);
VOID __security_init_cookie(VOID) {}
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "%s: line %d: %s\n", scenario, __LINE__, #x); _Exit(99); } } while (0)

static const char *scenario;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed;
static _Thread_local DWORD last_error;
static _Thread_local int in_notice;
static int is(const char *name) { return !strcmp(scenario, name); }
static void enter(void) { pthread_mutex_lock(&lock); }
static void leave(void) { pthread_cond_broadcast(&changed); pthread_mutex_unlock(&lock); }
static BOOL fail(DWORD error) { last_error = error; return FALSE; }
DWORD GetLastError(void) { return last_error; }
ULONGLONG GetTickCount64(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (ULONGLONG)now.tv_sec * 1000u + (ULONGLONG)now.tv_nsec / 1000000u;
}
/* Waits, with the lock held, for a change or until the time comes. */
static int until(ULONGLONG when) {
    struct timespec t = {(time_t)(when / 1000u), (long)(when % 1000u) * 1000000};
    return !pthread_cond_timedwait(&changed, &lock, &t);
}
/* The main thread expects this within the time, and never needs longer. */
#define EXPECT(ms, condition) do { \
    ULONGLONG when_ = GetTickCount64() + (ms); \
    enter(); \
    while (!(condition)) if (!until(when_) && !(condition)) { \
        fprintf(stderr, "%s: line %d: not within %u ms: %s\n", scenario, __LINE__, (unsigned)(ms), #condition); _Exit(99); } \
    leave(); } while (0)
/* Lets time pass and checks that this stays true. */
#define STAYS(ms, condition) do { \
    ULONGLONG when_ = GetTickCount64() + (ms); \
    enter(); \
    do REQUIRE(condition); while (until(when_) || GetTickCount64() < when_); \
    leave(); } while (0)

static int same(const WCHAR *a, const WCHAR *b) { while (*a && *a == *b) ++a, ++b; return *a == *b; }
int lstrlenW(const WCHAR *s) { int n = 0; while (s[n]) ++n; return n; }
static int clean(const void *p, size_t n) { const uint8_t *b = p; while (n--) if (*b++) return 0; return 1; }

/* ------------------------------------------------------------- events */
typedef struct { int magic, manual, set; } EVENT;
static unsigned events_made, events_closed;
HANDLE CreateEventW(void *security, BOOL manual, BOOL set, const WCHAR *name) {
    EVENT *e = malloc(sizeof(*e));
    REQUIRE(e && !security && !name);
    *e = (EVENT){0xe0e0, manual, set};
    events_made++;
    return e;
}
static EVENT *event(HANDLE h) { EVENT *e = h; REQUIRE(e && e->magic == 0xe0e0); return e; }
BOOL SetEvent(HANDLE h) { enter(); event(h)->set = 1; leave(); return TRUE; }
BOOL ResetEvent(HANDLE h) { enter(); event(h)->set = 0; leave(); return TRUE; }
DWORD WaitForMultipleObjects(DWORD count, const HANDLE *handles, BOOL all, DWORD ms) {
    ULONGLONG when = GetTickCount64() + ms;
    DWORD i;
    REQUIRE(count && !all);
    enter();
    for (;;) {
        for (i = 0; i < count; ++i) if (event(handles[i])->set) {
            if (!event(handles[i])->manual) event(handles[i])->set = 0;
            leave();
            return WAIT_OBJECT_0 + i;
        }
        if (ms == INFINITE) pthread_cond_wait(&changed, &lock);
        else if (GetTickCount64() >= when) { leave(); return WAIT_TIMEOUT; }
        else until(when);
    }
}
DWORD WaitForSingleObject(HANDLE h, DWORD ms) { return WaitForMultipleObjects(1, &h, FALSE, ms); }

/* ------------------------------------------------------------- the service's secrets */
static void *secrets; static size_t secrets_size;
BOOL VirtualLock(void *p, SIZE_T n) {
    REQUIRE(!secrets && n >= sizeof(CEN_WIFI_CREDENTIAL) + 2048);
    secrets = p; secrets_size = n;
    return TRUE;
}

/* ------------------------------------------------------------- the device */
static const WCHAR path[] = L"\\\\?\\AURORA#N1ALPHA#3&0&1#{a81a0d71-dbe7-44c1-a91a-f31abaf7c05b}";
static const WCHAR instance[] = L"AURORA\\N1ALPHA\\3&0&1";
static const WCHAR adapter_text[] = L"{01234567-89AB-CDEF-0123-456789ABCDEF}";
static const GUID adapter = {0x01234567, 0x89ab, 0xcdef, {0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef}};
static struct {
    unsigned present; /* number of devices */
    int adapter_known, default_mode, refuse;
    int open;
    OVERLAPPED *wait; CEN_WIFI_CREDENTIAL_REQUEST *question; /* the pending WAIT */
    CEN_WIFI_CREDENTIAL answer;
    unsigned looks, opens, closes, waits, questions, answers, cancels;
    ULONGLONG closed_at, answered_at;
} dev;
static uint8_t asked[32]; static unsigned asked_length; static uint32_t asked_id = 40;
static unsigned lookups, plain_reads;

static void want_guid(const GUID *guid) { static const GUID want = CEN_WIFI_INTERFACE_GUID; REQUIRE(!memcmp(guid, &want, sizeof(want))); }
DWORD CM_Get_Device_Interface_List_SizeW(ULONG *length, GUID *guid, WCHAR *device, ULONG flags) {
    want_guid(guid);
    REQUIRE(!device && flags == CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    enter(); dev.looks++; *length = (ULONG)(dev.present * ARRAYSIZE(path) + 1); leave();
    return 0;
}
DWORD CM_Get_Device_Interface_ListW(GUID *guid, WCHAR *device, WCHAR *list, ULONG capacity, ULONG flags) {
    unsigned i;
    want_guid(guid);
    REQUIRE(!device && flags == CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
    enter();
    REQUIRE(dev.present * ARRAYSIZE(path) + 1 <= capacity);
    for (i = 0; i < dev.present; ++i) memcpy(list + i * ARRAYSIZE(path), path, sizeof(path));
    list[i * ARRAYSIZE(path)] = 0;
    leave();
    return 0;
}
DWORD CM_Get_Device_Interface_PropertyW(const WCHAR *name, const DEVPROPKEY *key, DEVPROPTYPE *type, BYTE *out, ULONG *size, ULONG flags) {
    REQUIRE(same(name, path) && !memcmp(key, &DEVPKEY_Device_InstanceId, sizeof(*key)) && *size >= sizeof(instance) && !flags);
    memcpy(out, instance, sizeof(instance)); *size = sizeof(instance); *type = DEVPROP_TYPE_STRING;
    return 0;
}
DWORD CM_Locate_DevNodeW(DEVINST *node, WCHAR *id, ULONG flags) { REQUIRE(same(id, instance) && !flags); *node = 77; return 0; }
static int keys_open;
DWORD CM_Open_DevNode_Key(DEVINST node, ULONG access, ULONG profile, ULONG disposition, HKEY *key, ULONG flags) {
    REQUIRE(node == 77 && access == KEY_QUERY_VALUE && !profile && disposition == RegDisposition_OpenExisting && flags == CM_REGISTRY_SOFTWARE);
    keys_open++; *key = &keys_open;
    return 0;
}
LONG RegGetValueW(HKEY key, const WCHAR *sub, const WCHAR *name, DWORD flags, DWORD *type, void *out, DWORD *size) {
    int known;
    REQUIRE(key == &keys_open && keys_open == 1 && !sub && same(name, L"NetCfgInstanceId") && flags == RRF_RT_REG_SZ && !type);
    enter(); known = dev.adapter_known; leave();
    if (!known) return ERROR_FILE_NOT_FOUND;
    REQUIRE(*size >= sizeof(adapter_text));
    memcpy(out, adapter_text, sizeof(adapter_text)); *size = sizeof(adapter_text);
    return 0;
}
LONG RegCloseKey(HKEY key) { REQUIRE(key == &keys_open && keys_open-- == 1); return 0; }
LONG CLSIDFromString(const WCHAR *text, GUID *guid) { REQUIRE(same(text, adapter_text)); *guid = adapter; return S_OK; }
#define DEVICE ((HANDLE)&dev)
HANDLE CreateFileW(const WCHAR *name, DWORD access, DWORD sharing, void *sa, DWORD creation, DWORD flags, HANDLE templ) {
    REQUIRE(same(name, path) && access == (GENERIC_READ | GENERIC_WRITE) && sharing == (FILE_SHARE_READ | FILE_SHARE_WRITE));
    REQUIRE(!sa && creation == OPEN_EXISTING && flags == FILE_FLAG_OVERLAPPED && !templ);
    enter();
    REQUIRE(!dev.open);
    if (is("open-fails") && !dev.opens) { dev.opens++; dev.closes++; leave(); last_error = ERROR_FILE_NOT_FOUND; return INVALID_HANDLE_VALUE; }
    dev.open = 1; dev.opens++;
    leave();
    return DEVICE;
}
BOOL CloseHandle(HANDLE h) {
    enter();
    if (h == DEVICE) {
        REQUIRE(dev.open && !dev.wait); /* a request left behind would write to memory that is gone */
        dev.open = 0; dev.closes++; dev.closed_at = GetTickCount64();
    } else {
        event(h)->magic = 0; free(h); events_closed++;
    }
    leave();
    return TRUE;
}
static void complete(DWORD status, DWORD length) { /* the pending WAIT, lock held */
    OVERLAPPED *io = dev.wait;
    dev.wait = NULL; dev.question = NULL;
    io->Internal = status; io->InternalHigh = length;
    event(io->hEvent)->set = 1;
}
BOOL DeviceIoControl(HANDLE h, DWORD code, void *in, DWORD in_length, void *out, DWORD out_length, DWORD *returned, OVERLAPPED *io) {
    enter();
    REQUIRE(h == DEVICE && dev.open && !returned && io && io->hEvent && !event(io->hEvent)->set);
    if (code == IOCTL_CEN_WIFI_CREDENTIAL_WAIT) {
        REQUIRE(!in && !in_length && out && out_length == sizeof(CEN_WIFI_CREDENTIAL_REQUEST) && !dev.wait);
        REQUIRE(secrets && clean(secrets, secrets_size)); /* nothing outlives the answer */
        dev.waits++;
        if (dev.default_mode) { leave(); return fail(ERROR_INVALID_FUNCTION); }
        io->Internal = ERROR_IO_PENDING;
        dev.wait = io; dev.question = out;
        leave();
        return fail(ERROR_IO_PENDING);
    }
    REQUIRE(code == IOCTL_CEN_WIFI_CREDENTIAL_SET && !out && !out_length && in && in_length == sizeof(dev.answer));
    REQUIRE((uint8_t *)in >= (uint8_t *)secrets && (uint8_t *)in + in_length <= (uint8_t *)secrets + secrets_size);
    memcpy(&dev.answer, in, sizeof(dev.answer));
    dev.answers++; dev.answered_at = GetTickCount64();
    if (dev.refuse) { leave(); return fail(ERROR_BAD_COMMAND); }
    io->Internal = 0; io->InternalHigh = 0; event(io->hEvent)->set = 1;
    leave();
    return TRUE;
}
BOOL CancelIoEx(HANDLE h, OVERLAPPED *io) {
    BOOL found;
    enter();
    REQUIRE(h == DEVICE && dev.open);
    dev.cancels++;
    found = dev.wait == io;
    if (found) complete(ERROR_OPERATION_ABORTED, 0);
    leave();
    return found ? TRUE : fail(ERROR_NOT_FOUND);
}
BOOL GetOverlappedResult(HANDLE h, OVERLAPPED *io, DWORD *returned, BOOL wait) {
    REQUIRE(h == DEVICE && wait);
    enter();
    while (io->Internal == ERROR_IO_PENDING) pthread_cond_wait(&changed, &lock);
    *returned = (DWORD)io->InternalHigh;
    leave();
    return io->Internal ? fail((DWORD)io->Internal) : TRUE;
}

/* ------------------------------------------------------------- device notices */
typedef struct NOTICE { int used, type, running; PVOID context; PCM_NOTIFY_CALLBACK callback; } NOTICE;
static NOTICE notices[2]; /* by type: interface, handle */
static unsigned registered, unregistered;
DWORD CM_Register_Notification(CM_NOTIFY_FILTER *f, PVOID context, PCM_NOTIFY_CALLBACK callback, HCMNOTIFICATION *out) {
    REQUIRE(f->cbSize == sizeof(*f) && !f->Flags && !f->Reserved && callback);
    if (f->FilterType == CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE) want_guid(&f->u.DeviceInterface.ClassGuid);
    else REQUIRE(f->FilterType == CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE && f->u.DeviceHandle.hTarget == DEVICE && dev.open);
    if (is("no-device-notice") && f->FilterType == CM_NOTIFY_FILTER_TYPE_DEVICEHANDLE && dev.opens == 1) return 29;
    enter();
    REQUIRE(!notices[f->FilterType].used);
    notices[f->FilterType] = (NOTICE){1, f->FilterType, 0, context, callback};
    registered++; *out = &notices[f->FilterType];
    leave();
    return 0;
}
DWORD CM_Unregister_Notification(HCMNOTIFICATION h) {
    NOTICE *n = h;
    ULONGLONG when = GetTickCount64() + 10000;
    REQUIRE(!in_notice); /* Windows would wait for the caller itself */
    enter();
    REQUIRE(n->used);
    while (n->running) REQUIRE(until(when) || !n->running); /* it waits for the notice being handled */
    n->used = 0; unregistered++;
    leave();
    return 0;
}
static void notify(int type, CM_NOTIFY_ACTION action) {
    NOTICE *n = &notices[type];
    enter();
    if (!n->used) { leave(); return; }
    n->running++;
    leave();
    in_notice = 1;
    REQUIRE(!n->callback(n, n->context, action, NULL, 0));
    in_notice = 0;
    enter(); n->running--; leave();
}

/* ------------------------------------------------------------- saved profiles */
typedef struct {
    const char *name, *ssid, *authentication, *key;
    int hidden; /* Windows has not saved it yet */
} PROFILE;
static PROFILE profiles[4]; static unsigned profile_count;
static int key_stays_protected, unprotect_fails, wlan_stopped;
static unsigned wlan_open, wlan_memory, unprotected;
static uint8_t *decrypted; static size_t decrypted_size;
typedef struct { size_t size; int text; max_align_t data[]; } MEMORY;
static void *allocate(size_t size, int text) {
    MEMORY *m = calloc(1, sizeof(*m) + size);
    REQUIRE(m);
    m->size = size; m->text = text; wlan_memory++;
    return m->data;
}
VOID WlanFreeMemory(void *p) {
    MEMORY *m = (MEMORY *)((char *)p - offsetof(MEMORY, data));
    if (m->text) REQUIRE(clean(p, m->size)); /* a profile text is wiped before it goes back */
    wlan_memory--; free(m);
}
DWORD WlanOpenHandle(DWORD client, void *reserved, DWORD *version, HANDLE *handle) {
    int stopped;
    REQUIRE(client == 2 && !reserved && version);
    enter(); lookups++; stopped = wlan_stopped; leave();
    if (stopped) return ERROR_SERVICE_NOT_ACTIVE;
    wlan_open++; *version = 2; *handle = &wlan_open;
    return 0;
}
DWORD WlanCloseHandle(HANDLE h, void *reserved) { REQUIRE(h == &wlan_open && wlan_open-- == 1 && !reserved); return 0; }
DWORD WlanGetProfileList(HANDLE h, const GUID *guid, void *reserved, WLAN_PROFILE_INFO_LIST **out) {
    WLAN_PROFILE_INFO_LIST *list = allocate(sizeof(*list) + 4 * sizeof(WLAN_PROFILE_INFO), 0);
    unsigned i, k;
    REQUIRE(h == &wlan_open && !memcmp(guid, &adapter, sizeof(adapter)) && !reserved);
    enter();
    for (i = 0; i < profile_count; ++i) if (!profiles[i].hidden) {
        for (k = 0; profiles[i].name[k]; ++k) list->ProfileInfo[list->dwNumberOfItems].strProfileName[k] = (uint8_t)profiles[i].name[k];
        list->dwNumberOfItems++;
    }
    leave();
    *out = list;
    return 0;
}
DWORD WlanGetProfile(HANDLE h, const GUID *guid, const WCHAR *name, void *reserved, WCHAR **out, DWORD *flags, DWORD *access) {
    char text[2048], hex[65], key[160] = "";
    const PROFILE *p = NULL;
    unsigned i, k, plain;
    WCHAR *wide;
    REQUIRE(h == &wlan_open && !memcmp(guid, &adapter, sizeof(adapter)) && !reserved && access);
    REQUIRE(*flags == 0 || *flags == WLAN_PROFILE_GET_PLAINTEXT_KEY);
    for (i = 0; i < profile_count && !p; ++i) {
        for (k = 0; profiles[i].name[k] && profiles[i].name[k] == name[k]; ++k) {}
        if (profiles[i].name[k] == name[k]) p = &profiles[i];
    }
    REQUIRE(p);
    plain = *flags == WLAN_PROFILE_GET_PLAINTEXT_KEY;
    if (plain) { /* only ever for the network the driver asked about */
        REQUIRE(asked_length == strlen(p->ssid) && !memcmp(asked, p->ssid, asked_length));
        enter(); plain_reads++; leave();
    }
    *flags = 0;
    for (i = 0; p->ssid[i]; ++i) snprintf(hex + 2 * i, 3, "%02X", (uint8_t)p->ssid[i]);
    plain = plain && !key_stays_protected; /* without the right Windows says nothing and leaves it encrypted */
    for (i = 0; p->key && p->key[i]; ++i) snprintf(key + (plain ? i : 2 * i), 3, plain ? "%c" : "%02X", (uint8_t)p->key[i] ^ (plain ? 0 : 0x5a));
    snprintf(text, sizeof(text),
        "<?xml version=\"1.0\"?>\r\n<WLANProfile xmlns=\"http://www.microsoft.com/networking/WLAN/profile/v1\">\r\n"
        "\t<name>%s</name>\r\n\t<SSIDConfig>\r\n\t\t<SSID>\r\n\t\t\t<hex>%s</hex>\r\n\t\t\t<name>%s</name>\r\n\t\t</SSID>\r\n\t</SSIDConfig>\r\n"
        "\t<connectionType>ESS</connectionType>\r\n\t<connectionMode>auto</connectionMode>\r\n\t<MSM>\r\n\t\t<security>\r\n"
        "\t\t\t<authEncryption>\r\n\t\t\t\t<authentication>%s</authentication>\r\n\t\t\t\t<encryption>AES</encryption>\r\n"
        "\t\t\t\t<useOneX>false</useOneX>\r\n\t\t\t</authEncryption>\r\n%s%s%s%s%s"
        "\t\t</security>\r\n\t</MSM>\r\n</WLANProfile>\r\n", p->name, hex, p->ssid, p->authentication,
        p->key ? "\t\t\t<sharedKey>\r\n\t\t\t\t<keyType>passPhrase</keyType>\r\n\t\t\t\t<protected>" : "",
        p->key ? (plain ? "false" : "true") : "", p->key ? "</protected>\r\n\t\t\t\t<keyMaterial>" : "",
        p->key ? key : "", p->key ? "</keyMaterial>\r\n\t\t\t</sharedKey>\r\n" : "");
    if (is("damaged-profile")) text[strlen(text) - 20] = 0;
    wide = allocate((strlen(text) + 1) * sizeof(WCHAR), 1);
    for (i = 0; text[i]; ++i) wide[i] = (uint8_t)text[i];
    *out = wide;
    return 0;
}
BOOL CryptUnprotectData(DATA_BLOB *in, WCHAR **description, DATA_BLOB *entropy, void *reserved, void *prompt, DWORD flags, DATA_BLOB *out) {
    DWORD i;
    REQUIRE(!description && !entropy && !reserved && !prompt && flags == CRYPTPROTECT_UI_FORBIDDEN && !decrypted);
    unprotected++;
    if (unprotect_fails) return fail(ERROR_INVALID_DATA);
    decrypted = malloc(decrypted_size = in->cbData + 1);
    REQUIRE(decrypted);
    for (i = 0; i < in->cbData; ++i) decrypted[i] = in->pbData[i] ^ 0x5a;
    decrypted[i] = 0; /* Windows ends the key with a zero */
    *out = (DATA_BLOB){in->cbData, decrypted};
    return TRUE;
}
HLOCAL LocalFree(HLOCAL p) {
    REQUIRE(p && p == decrypted && clean(decrypted, decrypted_size));
    free(decrypted); decrypted = NULL;
    return NULL;
}
static int derive_fails; static unsigned derived;
static uint8_t derived_byte(ULONG i) { return (uint8_t)(0xc0 + i); }
LONG BCryptDeriveKeyPBKDF2(HANDLE algorithm, UCHAR *password, ULONG length, UCHAR *salt, ULONG salt_length, ULONGLONG rounds,
                           UCHAR *out, ULONG out_length, ULONG flags) {
    ULONG i;
    REQUIRE(algorithm == BCRYPT_HMAC_SHA1_ALG_HANDLE && length >= 8 && length <= 63 && password[0] == 'r');
    REQUIRE(salt_length == asked_length && !memcmp(salt, asked, asked_length) && rounds == 4096 && out_length == 32 && !flags);
    derived++;
    if (derive_fails) return -1;
    for (i = 0; i < out_length; ++i) out[i] = derived_byte(i);
    return 0;
}

/* ------------------------------------------------------------- the service controller */
static LPHANDLER_FUNCTION_EX control;
static VOID (*service_main)(DWORD, WCHAR **);
static DWORD states[8], state_count, exit_code;
static ULONGLONG stopped_at;
SERVICE_STATUS_HANDLE RegisterServiceCtrlHandlerExW(const WCHAR *name, LPHANDLER_FUNCTION_EX handler, PVOID context) {
    REQUIRE(same(name, L"CentauriWifiHelper") && handler && !context);
    control = handler;
    return &states;
}
BOOL SetServiceStatus(SERVICE_STATUS_HANDLE h, SERVICE_STATUS *s) {
    REQUIRE(h == &states && s->dwServiceType == SERVICE_WIN32_OWN_PROCESS && state_count < ARRAYSIZE(states));
    REQUIRE(s->dwControlsAccepted == (s->dwCurrentState == SERVICE_RUNNING ? 5u : 0u));
    enter();
    if (s->dwCurrentState == SERVICE_STOPPED) { /* everything is given back, and no key is left */
        REQUIRE(!dev.open && dev.opens == dev.closes && registered == unregistered && !keys_open);
        REQUIRE(!wlan_open && !wlan_memory && !decrypted && events_made == events_closed + 4);
        REQUIRE(secrets && clean(secrets, secrets_size));
        stopped_at = GetTickCount64(); exit_code = s->dwWin32ExitCode;
    }
    states[state_count++] = s->dwCurrentState;
    leave();
    return TRUE;
}
static void *service_thread(void *unused) { service_main(1, NULL); return unused; }

/* ------------------------------------------------------------- what the main thread does */
#define WAITING (dev.wait != NULL)
static void network(unsigned at, const char *name, const char *ssid, const char *authentication, const char *key) {
    profiles[at] = (PROFILE){name, ssid, authentication, key, 0};
    if (profile_count <= at) profile_count = at + 1;
}
static void put_question(const char *ssid, uint8_t length, uint32_t version) {
    CEN_WIFI_CREDENTIAL_REQUEST q = {0};
    q.Version = version; q.RequestId = ++asked_id; q.SsidLength = length;
    memcpy(q.Ssid, ssid, strlen(ssid));
    enter();
    asked_length = (unsigned)strlen(ssid); memcpy(asked, ssid, asked_length);
    *dev.question = q; dev.questions++;
    complete(0, sizeof(q));
    leave();
}
static ULONGLONG asked_at;
static void ask(const char *ssid) { /* the driver waits 4 s for somebody to take its question */
    EXPECT(4000, WAITING);
    asked_at = GetTickCount64();
    put_question(ssid, (uint8_t)strlen(ssid), CEN_WIFI_CREDENTIAL_VERSION);
}
static unsigned answered;
/* and 5 s for the answer */
static const CEN_WIFI_CREDENTIAL *get_answer(DWORD status) {
    answered++;
    EXPECT(5000, dev.answers == answered);
    REQUIRE(dev.answer.Version == CEN_WIFI_CREDENTIAL_VERSION && dev.answer.RequestId == asked_id && dev.answer.Status == status);
    if (status) REQUIRE(clean(&dev.answer.PasswordLength, sizeof(dev.answer) - offsetof(CEN_WIFI_CREDENTIAL, PasswordLength)));
    return &dev.answer;
}
static void want_password(const char *password) {
    const CEN_WIFI_CREDENTIAL *a = get_answer(ERROR_SUCCESS);
    ULONG i;
    REQUIRE(a->PasswordLength == strlen(password) && !memcmp(a->Password, password, a->PasswordLength));
    REQUIRE(clean(a->Password + a->PasswordLength, sizeof(a->Password) - a->PasswordLength) && a->HavePmk == 1);
    for (i = 0; i < 32; ++i) REQUIRE(a->Pmk[i] == derived_byte(i));
}
static void arrive(void) { enter(); dev.present = 1; leave(); notify(0, CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL); }
/* Windows asks to remove the device: at once closed, or the removal is refused. */
static void query_remove(void) {
    ULONGLONG start = GetTickCount64();
    notify(1, CM_NOTIFY_ACTION_DEVICEQUERYREMOVE);
    enter();
    REQUIRE(!dev.open && GetTickCount64() - start < 1000);
    leave();
}
static ULONGLONG stop_at;
static void stop(void) {
    stop_at = GetTickCount64();
    REQUIRE(control(SERVICE_CONTROL_STOP, 0, NULL, NULL) == NO_ERROR);
}
#define OTHER "Neighbour"
#define HOME "Home net"
static void play(void) {
    if (is("saved-network")) {
        network(0, "a", OTHER, "WPA2PSK", "neighbour-key"); network(1, "b", HOME, "WPA3SAE", "right-password");
        ask(HOME); want_password("right-password");
        REQUIRE(plain_reads == 1 && !unprotected);
        ask(HOME); want_password("right-password"); /* and again at the next connect */
    } else if (is("encrypted-key")) {
        key_stays_protected = 1; network(0, "b", HOME, "WPA2PSK", "right-password");
        ask(HOME); want_password("right-password");
        REQUIRE(unprotected == 1);
    } else if (is("cannot-decrypt")) {
        key_stays_protected = unprotect_fails = 1; network(0, "b", HOME, "WPA2PSK", "right-password");
        ask(HOME); get_answer(ERROR_INVALID_DATA);
    } else if (is("hex-key")) {
        const CEN_WIFI_CREDENTIAL *a;
        network(0, "b", HOME, "WPA2PSK", "000102030405060708090a0b0c0d0e0f101112131415161718191A1B1C1D1E1F");
        ask(HOME); a = get_answer(ERROR_SUCCESS);
        for (unsigned i = 0; i < 32; ++i) REQUIRE(a->Pmk[i] == i);
        REQUIRE(a->HavePmk == 1 && !a->PasswordLength && clean(a->Password, sizeof(a->Password)) && !derived);
    } else if (is("no-derived-key")) {
        derive_fails = 1; network(0, "b", HOME, "WPA2PSK", "right-password");
        ask(HOME); get_answer(ERROR_ENCRYPTION_FAILED);
    } else if (is("saved-late")) {
        network(0, "a", OTHER, "WPA2PSK", "neighbour-key"); network(1, "b", HOME, "WPA3SAE", "right-password");
        profiles[1].hidden = 1;
        ask(HOME); STAYS(1500, dev.answers == 0);
        enter(); profiles[1].hidden = 0; leave();
        want_password("right-password");
    } else if (is("never-saved")) {
        network(0, "a", OTHER, "WPA2PSK", "neighbour-key");
        ask(HOME); get_answer(ERROR_NOT_FOUND);
        REQUIRE(!plain_reads && dev.answered_at - asked_at >= 2500);
    } else if (is("no-usable-profile")) {
        network(0, "a", HOME, "open", NULL); network(1, "b", HOME, "WPA2", NULL);
        ask(HOME); get_answer(ERROR_NOT_SUPPORTED);
        REQUIRE(!plain_reads);
    } else if (is("damaged-profile")) {
        network(0, "b", HOME, "WPA2PSK", "right-password");
        ask(HOME); get_answer(ERROR_INVALID_DATA);
        REQUIRE(!plain_reads);
    } else if (is("first-of-two")) {
        network(0, "open", HOME, "open", NULL); network(1, "new", HOME, "WPA3SAE", "right-password"); network(2, "old", HOME, "WPA2PSK", "retired-key");
        ask(HOME); want_password("right-password");
        REQUIRE(plain_reads == 1);
    } else if (is("wlan-service-late")) {
        network(0, "b", HOME, "WPA2PSK", "right-password"); wlan_stopped = 1;
        ask(HOME); STAYS(800, dev.answers == 0);
        enter(); wlan_stopped = 0; leave();
        want_password("right-password");
    } else if (is("other-network-next")) { /* the user picks another one while the first is looked up */
        network(0, "b", HOME, "WPA2PSK", "right-password");
        ask("Gone"); EXPECT(1000, lookups > 0);
        ask(HOME); /* taken within the driver's 4 s, although the first is still being looked up */
        answered = 1; want_password("right-password");
    } else if (is("answer-too-late")) {
        network(0, "b", HOME, "WPA2PSK", "right-password"); dev.refuse = 1;
        ask(HOME); want_password("right-password");
        EXPECT(1000, WAITING);
        dev.refuse = 0;
        ask(HOME); want_password("right-password");
        REQUIRE(dev.opens == 1);
    } else if (is("bad-question-length") || is("bad-question-version") || is("empty-question")) {
        network(0, "b", HOME, "WPA2PSK", "right-password");
        EXPECT(1000, WAITING);
        put_question(HOME, is("bad-question-length") ? 33 : is("empty-question") ? 0 : 8, is("bad-question-version") ? 2 : 1);
        EXPECT(1000, dev.closes == 1);
        REQUIRE(!lookups && !dev.answers);
        ask(HOME); want_password("right-password"); /* it tries again */
    } else if (is("stop-while-waiting")) {
        EXPECT(1000, WAITING);
    } else if (is("stop-while-looking")) {
        ask(HOME); EXPECT(1000, lookups > 0);
    } else if (is("shutdown")) {
        EXPECT(1000, WAITING);
        REQUIRE(control(SERVICE_CONTROL_INTERROGATE, 0, NULL, NULL) == NO_ERROR);
        REQUIRE(control(SERVICE_CONTROL_PAUSE, 0, NULL, NULL) == ERROR_CALL_NOT_IMPLEMENTED);
        STAYS(300, WAITING && state_count == 1);
        stop_at = GetTickCount64();
        REQUIRE(control(SERVICE_CONTROL_SHUTDOWN, 0, NULL, NULL) == NO_ERROR);
        return;
    } else if (is("remove-while-waiting")) {
        network(0, "b", HOME, "WPA2PSK", "right-password");
        EXPECT(1000, WAITING);
        query_remove();
        enter(); dev.present = 0; leave();
        STAYS(3000, !dev.open);
        arrive(); /* started again: back at once */
        EXPECT(500, WAITING);
        ask(HOME); want_password("right-password");
    } else if (is("remove-while-looking")) {
        ask(HOME); EXPECT(1000, lookups > 0);
        query_remove();
        REQUIRE(!dev.answers);
    } else if (is("removal-refused")) { /* another program holds the device: the removal does not happen */
        network(0, "b", HOME, "WPA2PSK", "right-password");
        EXPECT(1000, WAITING);
        query_remove(); notify(1, CM_NOTIFY_ACTION_DEVICEQUERYREMOVEFAILED);
        ask(HOME); want_password("right-password");
        REQUIRE(dev.opens == 2);
    } else if (is("surprise-removal")) {
        EXPECT(1000, WAITING);
        enter(); dev.present = 0; if (dev.wait) complete(ERROR_DEVICE_NOT_CONNECTED, 0); leave();
        notify(1, CM_NOTIFY_ACTION_DEVICEREMOVECOMPLETE);
        EXPECT(500, !dev.open);
        arrive(); EXPECT(3000, WAITING);
    } else if (is("default-setting")) { /* the driver does not know the controls: no polling */
        EXPECT(1000, dev.closes == 1);
        STAYS(5000, dev.opens == 1 && dev.waits == 1 && dev.looks == 1);
        enter(); dev.default_mode = 0; leave();
        arrive(); EXPECT(500, WAITING);
    } else if (is("no-device")) {
        EXPECT(1000, dev.looks == 1);
        STAYS(5000, dev.looks == 1);
        arrive(); EXPECT(500, WAITING);
    } else if (is("adapter-late") || is("open-fails") || is("no-device-notice")) {
        /* no arrival comes for a device that is there already: it has to try again by itself */
        EXPECT(1000, is("adapter-late") ? dev.looks == 1 : dev.closes == 1);
        STAYS(500, !WAITING && !dev.open);
        enter(); dev.adapter_known = 1; leave();
        EXPECT(3000, WAITING);
    } else if (is("two-devices")) {
        EXPECT(1000, dev.looks == 1);
        STAYS(500, !dev.opens);
        enter(); dev.present = 1; leave();
        EXPECT(3000, WAITING);
    } else {
        fprintf(stderr, "unknown scenario %s\n", scenario);
        _Exit(98);
    }
    stop();
}
BOOL StartServiceCtrlDispatcherW(const SERVICE_TABLE_ENTRYW *table) {
    pthread_t thread;
    REQUIRE(same(table[0].lpServiceName, L"CentauriWifiHelper") && !table[1].lpServiceName && !table[1].lpServiceProc);
    if (is("started-by-hand")) return fail(ERROR_FAILED_SERVICE_CONTROLLER_CONNECT);
    service_main = table[0].lpServiceProc;
    REQUIRE(!pthread_create(&thread, NULL, service_thread, NULL));
    EXPECT(1000, state_count == 1);
    play();
    EXPECT(1000, state_count == 3); /* also in the middle of a lookup */
    REQUIRE(states[0] == SERVICE_RUNNING && states[1] == SERVICE_STOP_PENDING && states[2] == SERVICE_STOPPED && !exit_code);
    REQUIRE(dev.answers == answered); /* none that nobody asked for */
    REQUIRE(!pthread_join(thread, NULL));
    return TRUE;
}
void ExitProcess(UINT code) {
    REQUIRE(code == (is("started-by-hand") ? 1063u : 0u));
    printf("RESULT exit=%u opens=%u closes=%u waits=%u questions=%u answers=%u lookups=%u key_reads=%u decrypts=%u derivations=%u "
           "cancels=%u notices=%u/%u answer_ms=%u stop_ms=%u\n",
           code, dev.opens, dev.closes, dev.waits, dev.questions, dev.answers, lookups, plain_reads, unprotected, derived,
           dev.cancels, registered, unregistered, dev.answers ? (unsigned)(dev.answered_at - asked_at) : 0u,
           stop_at ? (unsigned)(stopped_at - stop_at) : 0u);
    exit(0);
}
int main(int argc, char **argv) {
    pthread_condattr_t attributes;
    if (argc != 2) return 98;
    scenario = argv[1];
    pthread_condattr_init(&attributes);
    pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC);
    pthread_cond_init(&changed, &attributes);
    dev.present = is("no-device") ? 0 : is("two-devices") ? 2 : 1;
    dev.adapter_known = !is("adapter-late");
    dev.default_mode = is("default-setting");
    CentauriWifiHelperEntry();
    return 97;
}
