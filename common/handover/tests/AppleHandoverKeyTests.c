/* SPDX-License-Identifier: MIT */
/*
 * AppleHandoverKey.h, unchanged, against a simulated registry: keys with an owner, an access list,
 * a volatile flag, children and values, and links between them. K1 to K6 are the header's.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* -- What the header needs from ntifs.h ------------------------------------ */

#define _NTIFS_
#define _In_
#define _In_opt_
#define _Out_
#define _In_reads_bytes_(n)
#define _Out_writes_bytes_(n)
#define VOID void
#define TRUE 1
#define FALSE 0
#define FIELD_OFFSET(t, f) ((ULONG)offsetof(t, f))
#define NT_SUCCESS(s) ((s) >= 0)
#define STATUS_SUCCESS 0
#define STATUS_BUFFER_OVERFLOW ((NTSTATUS)0x80000005u)
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xC0000001u)
#define STATUS_ACCESS_DENIED ((NTSTATUS)0xC0000022u)
#define STATUS_OBJECT_TYPE_MISMATCH ((NTSTATUS)0xC0000024u)
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xC0000034u)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009Au)
#define STATUS_CANNOT_DELETE ((NTSTATUS)0xC0000121u)
#define STATUS_BUFFER_TOO_SMALL ((NTSTATUS)0xC0000023u)
#define OBJ_CASE_INSENSITIVE 0x40u
#define OBJ_OPENLINK 0x100u
#define OBJ_KERNEL_HANDLE 0x200u
#define KEY_SET_VALUE 0x2u
#define KEY_READ 0x20019u
#define KEY_ALL_ACCESS 0xF003Fu
#define DELETE 0x10000u
#define REG_OPTION_VOLATILE 1u
#define REG_CREATED_NEW_KEY 1u
#define REG_OPENED_EXISTING_KEY 2u
#define REG_BINARY 3u
#define REG_DWORD 4u
#define ACL_REVISION 2u
#define SECURITY_DESCRIPTOR_REVISION 1u
#define SE_DACL_PROTECTED 0x1000u
#define ACCESS_ALLOWED_ACE_TYPE 0u
#define OWNER_SECURITY_INFORMATION 1u
#define DACL_SECURITY_INFORMATION 4u
#define POOL_FLAG_PAGED 0x100u

typedef int32_t NTSTATUS;
typedef uint32_t ULONG;
typedef uint64_t ULONG64, ULONG_PTR;
typedef unsigned char BOOLEAN, *PBOOLEAN;
typedef void *PVOID, *HANDLE, *PSID, *PSECURITY_DESCRIPTOR;
typedef const wchar_t *PCWSTR;
typedef struct { PCWSTR Buffer; } UNICODE_STRING;
typedef struct { ULONG AceCount, Room; struct { ULONG Type; PSID Who; ULONG Mask; } Ace[2]; } ACL, *PACL;
typedef struct { struct { ULONG AceType; } Header; ULONG Mask; ULONG SidStart; } ACCESS_ALLOWED_ACE,
    *PACCESS_ALLOWED_ACE;
typedef struct { ULONG Control; PSID Owner; BOOLEAN Present; PACL Dacl; ACL Copy; } SECURITY_DESCRIPTOR;
typedef struct {
    UNICODE_STRING *Name;
    ULONG Attributes;
    HANDLE Root;
    SECURITY_DESCRIPTOR *Sd;
} OBJECT_ATTRIBUTES;
typedef struct { ULONG TitleIndex, Type, DataLength; unsigned char Data[1]; } KEY_VALUE_PARTIAL_INFORMATION;
enum { KeyValuePartialInformation = 2 };

#define RtlCopyMemory memcpy
#define RtlInitUnicodeString(u, s) ((u)->Buffer = (s))
#define InitializeObjectAttributes(o, n, a, r, s) \
    ((o)->Name = (n), (o)->Attributes = (a), (o)->Root = (r), (o)->Sd = (s))

/* A SID is a number here, and an entry's SidStart is one. */
static ULONG sid_system = 18u, sid_admins = 544u, sid_users = 545u;
static struct { PSID SeLocalSystemSid; } exports = { &sid_system };
#define SeExports (&exports)
#define RtlEqualSid(a, b) (*(const ULONG *)(a) == *(const ULONG *)(b))

/* -- The simulated registry ------------------------------------------------ */

struct value { PCWSTR name; ULONG type, size; unsigned char data[64]; };
struct key {
    bool exists, stable;     /* stable: outlives a restart */
    SECURITY_DESCRIPTOR sd;  /* Sd.Copy holds the list */
    int children;
    struct key *link;
    struct value values[4];
};
static struct key handover, target;
struct handle { struct key *key; ULONG access; bool open; };
static struct handle handles[16];
static int open_handles, pool_blocks;
static bool plant_in_between, plant_link, pool_empty, set_fails;

static int failures;
#define check(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
            failures++;                                                \
        }                                                              \
    } while (0)

static void set_list(struct key *k, PSID owner, int entries, PSID first)
{
    memset(&k->sd, 0, sizeof(k->sd));
    k->sd.Owner = owner;
    k->sd.Present = TRUE;
    k->sd.Copy.AceCount = (ULONG)entries;
    k->sd.Copy.Ace[0].Who = first;
    k->sd.Copy.Ace[0].Mask = KEY_ALL_ACCESS;
    k->sd.Copy.Ace[1].Who = &sid_users;
    k->sd.Copy.Ace[1].Mask = KEY_READ;
}

/* As under Services: administrators own it, administrators and users are in the list. */
static void inherit(struct key *k) { set_list(k, &sid_admins, 2, &sid_admins); }

static HANDLE new_handle(struct key *k, ULONG access)
{
    for (unsigned i = 0; i < 16u; i++) {
        if (!handles[i].open) {
            handles[i] = (struct handle){ k, access, true };
            open_handles++;
            return &handles[i];
        }
    }
    abort();
}

static NTSTATUS ZwClose(HANDLE h)
{
    check(((struct handle *)h)->open);
    ((struct handle *)h)->open = false;
    open_handles--;
    return STATUS_SUCCESS;
}

static struct key *follow(const OBJECT_ATTRIBUTES *oa)
{
    check((oa->Attributes & OBJ_KERNEL_HANDLE) != 0u);
    return handover.exists && handover.link != NULL && (oa->Attributes & OBJ_OPENLINK) == 0u
               ? handover.link : &handover;
}

static NTSTATUS ZwOpenKey(HANDLE *h, ULONG access, OBJECT_ATTRIBUTES *oa)
{
    struct key *k = follow(oa);

    if (!k->exists)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    *h = new_handle(k, access);
    return STATUS_SUCCESS;
}

static NTSTATUS ZwDeleteKey(HANDLE h)
{
    struct handle *o = h;

    if ((o->access & DELETE) == 0u)
        return STATUS_ACCESS_DENIED;
    if (o->key->children != 0)
        return STATUS_CANNOT_DELETE;
    memset(o->key, 0, sizeof(*o->key));
    if (plant_in_between) {
        o->key->exists = true;
        inherit(o->key);
        o->key->link = plant_link ? &target : NULL;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS ZwCreateKey(HANDLE *h, ULONG access, OBJECT_ATTRIBUTES *oa, ULONG title, void *class,
                            ULONG options, ULONG *disposition)
{
    struct key *k = follow(oa);

    (void)title;
    (void)class;
    *disposition = k->exists ? REG_OPENED_EXISTING_KEY : REG_CREATED_NEW_KEY;
    if (!k->exists) {
        memset(k, 0, sizeof(*k));
        k->exists = true;
        k->stable = (options & REG_OPTION_VOLATILE) == 0u;
        inherit(k);
        if (oa->Sd != NULL && oa->Sd->Present) {
            k->sd.Copy = *oa->Sd->Dacl;
            if ((oa->Sd->Control & SE_DACL_PROTECTED) == 0u) { /* the parent's entries are added */
                k->sd.Copy.Ace[1].Who = &sid_users;
                k->sd.Copy.AceCount = 2u;
            }
            if (oa->Sd->Owner != NULL)
                k->sd.Owner = oa->Sd->Owner;
        }
    }
    *h = new_handle(k, access);
    return STATUS_SUCCESS;
}

static NTSTATUS ZwSetValueKey(HANDLE h, UNICODE_STRING *name, ULONG title, ULONG type, PVOID data, ULONG size)
{
    struct handle *o = h;

    (void)title;
    if (set_fails || (o->access & KEY_SET_VALUE) == 0u)
        return STATUS_UNSUCCESSFUL;
    for (unsigned i = 0; i < 4u; i++) {
        struct value *v = &o->key->values[i];

        if (v->name == NULL || wcscmp(v->name, name->Buffer) == 0) {
            *v = (struct value){ name->Buffer, type, size, { 0 } };
            memcpy(v->data, data, size);
            return STATUS_SUCCESS;
        }
    }
    abort();
}

static NTSTATUS ZwQueryValueKey(HANDLE h, UNICODE_STRING *name, int class, PVOID out, ULONG room, ULONG *length)
{
    const ULONG head = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data);
    struct handle *o = h;

    check(class == KeyValuePartialInformation);
    for (unsigned i = 0; i < 4u; i++) {
        const struct value *v = &o->key->values[i];
        KEY_VALUE_PARTIAL_INFORMATION *info = out;

        if (v->name == NULL || wcscmp(v->name, name->Buffer) != 0)
            continue;
        *length = head + v->size;
        if (room < head)
            return STATUS_BUFFER_TOO_SMALL;
        info->Type = v->type;
        info->DataLength = v->size;
        memcpy(info->Data, v->data, v->size < room - head ? v->size : room - head);
        return v->size > room - head ? STATUS_BUFFER_OVERFLOW : STATUS_SUCCESS;
    }
    return STATUS_OBJECT_NAME_NOT_FOUND;
}

static NTSTATUS ZwQuerySecurityObject(HANDLE h, ULONG what, PSECURITY_DESCRIPTOR sd, ULONG room, ULONG *length)
{
    struct handle *o = h;
    SECURITY_DESCRIPTOR *d = sd;

    check(what == (OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION));
    *length = sizeof(*d);
    if (room < sizeof(*d))
        return STATUS_BUFFER_TOO_SMALL;
    *d = o->key->sd;
    d->Dacl = &d->Copy;
    return STATUS_SUCCESS;
}

static NTSTATUS RtlCreateAcl(PACL a, ULONG size, ULONG rev)
{
    check(rev == ACL_REVISION);
    memset(a, 0, sizeof(*a));
    a->Room = size;
    return STATUS_SUCCESS;
}
static NTSTATUS RtlAddAccessAllowedAce(PACL a, ULONG rev, ULONG mask, PSID who)
{
    (void)rev;
    a->Ace[a->AceCount].Who = who;
    a->Ace[a->AceCount].Mask = mask;
    a->AceCount++;
    return STATUS_SUCCESS;
}
static NTSTATUS RtlCreateSecurityDescriptor(SECURITY_DESCRIPTOR *sd, ULONG rev)
{
    (void)rev;
    memset(sd, 0, sizeof(*sd));
    return STATUS_SUCCESS;
}
static NTSTATUS RtlSetOwnerSecurityDescriptor(SECURITY_DESCRIPTOR *sd, PSID who, BOOLEAN d)
{
    (void)d;
    sd->Owner = who;
    return STATUS_SUCCESS;
}
static NTSTATUS RtlSetDaclSecurityDescriptor(SECURITY_DESCRIPTOR *sd, BOOLEAN p, PACL a, BOOLEAN d)
{
    (void)d;
    sd->Present = p;
    sd->Dacl = a;
    return STATUS_SUCCESS;
}
static NTSTATUS RtlGetOwnerSecurityDescriptor(PSECURITY_DESCRIPTOR sd, PSID *who, BOOLEAN *d)
{
    *who = ((SECURITY_DESCRIPTOR *)sd)->Owner;
    *d = FALSE;
    return STATUS_SUCCESS;
}
static NTSTATUS RtlGetDaclSecurityDescriptor(PSECURITY_DESCRIPTOR sd, BOOLEAN *p, PACL *a, BOOLEAN *d)
{
    *p = ((SECURITY_DESCRIPTOR *)sd)->Present;
    *a = *p ? ((SECURITY_DESCRIPTOR *)sd)->Dacl : NULL;
    *d = FALSE;
    return STATUS_SUCCESS;
}
static NTSTATUS RtlGetAce(PACL a, ULONG i, PVOID *out)
{
    static ACCESS_ALLOWED_ACE ace;

    ace.Header.AceType = a->Ace[i].Type;
    ace.Mask = a->Ace[i].Mask;
    ace.SidStart = *(const ULONG *)a->Ace[i].Who;
    *out = &ace;
    return STATUS_SUCCESS;
}

static PVOID ExAllocatePool2(ULONG64 flags, size_t size, ULONG tag)
{
    (void)flags;
    (void)tag;
    if (pool_empty)
        return NULL;
    pool_blocks++;
    return calloc(1, size);
}
static void ExFreePoolWithTag(PVOID p, ULONG tag)
{
    (void)tag;
    pool_blocks--;
    free(p);
}

#include "../AppleHandoverKey.h"

/* -- The cases ------------------------------------------------------------- */

static void reset(void)
{
    memset(&handover, 0, sizeof(handover));
    memset(&target, 0, sizeof(target));
    plant_in_between = plant_link = pool_empty = set_fails = false;
}

/* A key somebody else made, with a record in it. */
static void plant(bool stable)
{
    static const ULONG forged = 0x666u;

    handover.exists = true;
    handover.stable = stable;
    inherit(&handover);
    handover.values[0] = (struct value){ L"Record", REG_BINARY, sizeof(forged), { 0 } };
    memcpy(handover.values[0].data, &forged, sizeof(forged));
}

static bool only_system(const struct key *k)
{
    return k->exists && !k->stable && RtlEqualSid(k->sd.Owner, &sid_system) &&
           k->sd.Copy.AceCount == 1u && RtlEqualSid(k->sd.Copy.Ace[0].Who, &sid_system);
}

/* One driver leaves a record, the next takes it, and a third finds nothing (K1, K4). */
static void test_round_trip(void)
{
    ULONG record = 0x12345678u, read = 0u;
    BOOLEAN ours = FALSE;
    HANDLE key;

    reset();
    check(AppleHandoverKeyOpen(NULL, L"Handover", &ours) == NULL && !ours);
    key = AppleHandoverKeyCreate(NULL, L"Handover");
    check(key != NULL && only_system(&handover));
    check(AppleHandoverKeyWrite(key, L"Record", REG_BINARY, &record, sizeof(record)) == STATUS_SUCCESS);
    ZwClose(key);

    key = AppleHandoverKeyOpen(NULL, L"Handover", &ours);
    check(key != NULL && ours);
    check(AppleHandoverKeyRead(key, L"Record", REG_BINARY, &read, sizeof(read)) == STATUS_SUCCESS);
    check(read == record);
    check(ZwDeleteKey(key) == STATUS_SUCCESS);
    ZwClose(key);
    check(AppleHandoverKeyOpen(NULL, L"Handover", &ours) == NULL);
}

/* K2: whatever is there goes first; a key that cannot go, or comes back, is not used. */
static void test_planted(void)
{
    HANDLE key;

    for (int stable = 0; stable < 2; stable++) {
        reset();
        plant(stable != 0);
        key = AppleHandoverKeyCreate(NULL, L"Handover");
        check(key != NULL && only_system(&handover) && handover.values[0].name == NULL);
        ZwClose(key);
    }
    reset();
    plant(true);
    handover.children = 1;
    check(AppleHandoverKeyCreate(NULL, L"Handover") == NULL);
    reset();
    plant(false);
    plant_in_between = true;
    check(AppleHandoverKeyCreate(NULL, L"Handover") == NULL);
}

/* K3 */
static void test_foreign(void)
{
    static const struct { PSID owner, first; int entries; bool present; ULONG type; bool ours; } keys[] = {
        { &sid_system, &sid_system, 1, true, ACCESS_ALLOWED_ACE_TYPE, true },
        { &sid_admins, &sid_system, 1, true, ACCESS_ALLOWED_ACE_TYPE, false },
        { &sid_system, &sid_admins, 1, true, ACCESS_ALLOWED_ACE_TYPE, false },
        { &sid_system, &sid_system, 2, true, ACCESS_ALLOWED_ACE_TYPE, false },
        { &sid_system, &sid_system, 0, true, ACCESS_ALLOWED_ACE_TYPE, false },
        { &sid_system, &sid_system, 1, false, ACCESS_ALLOWED_ACE_TYPE, false }, /* no list: everybody */
        { &sid_system, &sid_system, 1, true, 1u, false },                       /* a denying entry */
        { NULL, &sid_system, 1, true, ACCESS_ALLOWED_ACE_TYPE, false },
    };

    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        BOOLEAN ours = 2u;
        HANDLE key;

        reset();
        handover.exists = true;
        set_list(&handover, keys[i].owner, keys[i].entries, keys[i].first);
        handover.sd.Present = keys[i].present;
        handover.sd.Copy.Ace[0].Type = keys[i].type;
        key = AppleHandoverKeyOpen(NULL, L"Handover", &ours);
        check(key != NULL && ours == keys[i].ours);
        ZwClose(key);
    }
}

/* K5 */
static void test_values(void)
{
    unsigned char big[12] = { 1, 2, 3 };
    ULONG number = 7u, read = 99u;
    BOOLEAN ours;
    HANDLE key;

    reset();
    key = AppleHandoverKeyCreate(NULL, L"Handover");
    check(AppleHandoverKeyWrite(key, L"Number", REG_DWORD, &number, sizeof(number)) == STATUS_SUCCESS);
    check(AppleHandoverKeyWrite(key, L"Big", REG_BINARY, big, sizeof(big)) == STATUS_SUCCESS);
    check(AppleHandoverKeyWrite(key, L"Small", REG_BINARY, big, 2u) == STATUS_SUCCESS);
    set_fails = true;
    check(!NT_SUCCESS(AppleHandoverKeyWrite(key, L"Lost", REG_DWORD, &number, sizeof(number))));
    ZwClose(key);

    key = AppleHandoverKeyOpen(NULL, L"Handover", &ours);
    check(AppleHandoverKeyRead(key, L"None", REG_DWORD, &read, 4u) == STATUS_OBJECT_NAME_NOT_FOUND);
    check(AppleHandoverKeyRead(key, L"Number", REG_BINARY, &read, 4u) == STATUS_OBJECT_TYPE_MISMATCH);
    check(AppleHandoverKeyRead(key, L"Big", REG_BINARY, &read, 4u) == STATUS_OBJECT_TYPE_MISMATCH);
    check(AppleHandoverKeyRead(key, L"Small", REG_BINARY, &read, 4u) == STATUS_OBJECT_TYPE_MISMATCH);
    pool_empty = true;
    check(AppleHandoverKeyRead(key, L"Number", REG_DWORD, &read, 4u) == STATUS_INSUFFICIENT_RESOURCES);
    pool_empty = false;
    check(read == 99u);
    check(AppleHandoverKeyRead(key, L"Number", REG_DWORD, &read, 4u) == STATUS_SUCCESS && read == 7u);
    ZwClose(key);
}

/* K6: the link goes, what it points to stays as it is. */
static void test_link(void)
{
    BOOLEAN ours = TRUE;
    HANDLE key;

    for (int create = 0; create < 2; create++) {
        reset();
        plant(true);
        handover.link = &target;
        target.exists = true;
        set_list(&target, &sid_system, 1, &sid_system);
        if (create != 0) {
            key = AppleHandoverKeyCreate(NULL, L"Handover");
            check(key != NULL && only_system(&handover) && handover.link == NULL);
        } else {
            key = AppleHandoverKeyOpen(NULL, L"Handover", &ours);
            check(key != NULL && !ours);
            check(ZwDeleteKey(key) == STATUS_SUCCESS);
        }
        check(target.exists && target.values[0].name == NULL);
        ZwClose(key);
    }
    reset(); /* a link to a key that does not exist, made in between */
    plant(false);
    plant_in_between = plant_link = true;
    check(AppleHandoverKeyCreate(NULL, L"Handover") == NULL);
    check(!target.exists);
}

int main(void)
{
    test_round_trip();
    test_planted();
    test_foreign();
    test_values();
    test_link();
    check(open_handles == 0);
    check(pool_blocks == 0);
    if (failures != 0) {
        printf("AppleHandoverKey: %d FAILED\n", failures);
        return 1;
    }
    printf("AppleHandoverKey: all tests passed\n");
    return 0;
}
