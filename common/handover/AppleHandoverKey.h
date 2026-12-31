/* SPDX-License-Identifier: MIT */
#ifndef AURORA_COMMON_HANDOVER_KEY_H
#define AURORA_COMMON_HANDOVER_KEY_H

/*
 * The registry key in which a driver leaves a record for the version that replaces it while Windows
 * runs. The next driver acts on that record inside the kernel, so nobody but the system may write
 * or read it.
 *
 * What can go wrong (written before the code; repo AGENTS.md):
 *
 *   K1  the key gets the access list of its parent: users read it, administrators write it. It is
 *       made with its own list, SYSTEM only. SYSTEM owns it too, as an owner may change the list;
 *   K2  the key is there already, with somebody's own list or not volatile, so that it outlives a
 *       restart. Creating it would silently open that one. It is deleted first, and a key that was
 *       not created by the call is not used, also when it appears in between;
 *   K3  the reader finds a key that somebody else made: Ours is FALSE, and nothing in it counts;
 *   K4  a record is used twice. The reader deletes the key before it acts on what it read;
 *   K5  a value of another type or size: refused, and told from one that is not there;
 *   K6  the key is a link. It is opened itself, so what it points to is not read, deleted or made.
 *
 * All at PASSIVE_LEVEL. Include this before ntddk.h: access lists are in ntifs.h.
 */

#ifndef _NTIFS_
#include <ntifs.h>
#endif

#define APPLE_HANDOVER_KEY_TAG 'KvoH'

/* K3: owner and access list are as AppleHandoverKeyCreate makes them. */
static __inline BOOLEAN
AppleHandoverKeyOnlySystem(_In_ HANDLE Key)
{
    PSID system = SeExports->SeLocalSystemSid;
    ULONG64 space[32]; /* a longer descriptor is not ours */
    PSECURITY_DESCRIPTOR sd = (PSECURITY_DESCRIPTOR)space;
    PACCESS_ALLOWED_ACE ace = NULL;
    PSID owner = NULL;
    PACL acl = NULL;
    BOOLEAN present = FALSE;
    BOOLEAN defaulted = FALSE;
    ULONG length = 0u;

    return NT_SUCCESS(ZwQuerySecurityObject(Key,
                                            OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                            sd, sizeof(space), &length)) &&
           NT_SUCCESS(RtlGetOwnerSecurityDescriptor(sd, &owner, &defaulted)) && owner != NULL &&
           RtlEqualSid(owner, system) &&
           NT_SUCCESS(RtlGetDaclSecurityDescriptor(sd, &present, &acl, &defaulted)) && present &&
           acl != NULL && acl->AceCount == 1u && NT_SUCCESS(RtlGetAce(acl, 0u, (PVOID *)&ace)) &&
           ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE &&
           RtlEqualSid((PSID)&ace->SidStart, system);
}

/* The key to read, and to delete with ZwDeleteKey (K4); NULL: there is none. Root may be NULL. */
static __inline HANDLE
AppleHandoverKeyOpen(_In_opt_ HANDLE Root, _In_ PCWSTR Path, _Out_ PBOOLEAN Ours)
{
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    HANDLE key = NULL;

    *Ours = FALSE;
    RtlInitUnicodeString(&path, Path);
    InitializeObjectAttributes(&oa, &path, /* K6 */
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_OPENLINK, Root, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&key, KEY_READ | DELETE, &oa)))
        return NULL;
    *Ours = AppleHandoverKeyOnlySystem(key);
    return key;
}

/* A new, empty key to write to; NULL: it could not be made. */
static __inline HANDLE
AppleHandoverKeyCreate(_In_opt_ HANDLE Root, _In_ PCWSTR Path)
{
    PSID system = SeExports->SeLocalSystemSid;
    ULONG aclSpace[32]; /* one entry */
    PACL acl = (PACL)aclSpace;
    SECURITY_DESCRIPTOR sd;
    UNICODE_STRING path;
    OBJECT_ATTRIBUTES oa;
    HANDLE key = NULL;
    ULONG disposition = 0u;
    BOOLEAN ours;

    if (!NT_SUCCESS(RtlCreateAcl(acl, sizeof(aclSpace), ACL_REVISION)) ||
        !NT_SUCCESS(RtlAddAccessAllowedAce(acl, ACL_REVISION, KEY_ALL_ACCESS, system)) ||
        !NT_SUCCESS(RtlCreateSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION)) ||
        !NT_SUCCESS(RtlSetOwnerSecurityDescriptor(&sd, system, FALSE)) ||
        !NT_SUCCESS(RtlSetDaclSecurityDescriptor(&sd, TRUE, acl, FALSE)))
        return NULL;
    sd.Control |= SE_DACL_PROTECTED;

    key = AppleHandoverKeyOpen(Root, Path, &ours); /* K2 */
    if (key != NULL) {
        (VOID)ZwDeleteKey(key);
        ZwClose(key);
        key = NULL;
    }
    RtlInitUnicodeString(&path, Path);
    InitializeObjectAttributes(&oa, &path, /* K6 */
                               OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE | OBJ_OPENLINK, Root, &sd);
    if (!NT_SUCCESS(ZwCreateKey(&key, KEY_SET_VALUE | DELETE, &oa, 0, NULL, REG_OPTION_VOLATILE,
                                &disposition)))
        return NULL;
    if (disposition != REG_CREATED_NEW_KEY) {
        ZwClose(key);
        return NULL;
    }
    return key;
}

static __inline NTSTATUS
AppleHandoverKeyWrite(_In_ HANDLE Key, _In_ PCWSTR Name, _In_ ULONG Type,
                      _In_reads_bytes_(Size) const VOID *Data, _In_ ULONG Size)
{
    UNICODE_STRING name;

    RtlInitUnicodeString(&name, Name);
    return ZwSetValueKey(Key, &name, 0, Type, (PVOID)(ULONG_PTR)Data, Size);
}

/*
 * K5: STATUS_OBJECT_NAME_NOT_FOUND when there is no such value, STATUS_OBJECT_TYPE_MISMATCH when it
 * is not of this type and exactly this size. Data is only written on success.
 */
static __inline NTSTATUS
AppleHandoverKeyRead(_In_ HANDLE Key, _In_ PCWSTR Name, _In_ ULONG Type,
                     _Out_writes_bytes_(Size) PVOID Data, _In_ ULONG Size)
{
    const ULONG room = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + Size;
    KEY_VALUE_PARTIAL_INFORMATION *info;
    UNICODE_STRING name;
    ULONG length = 0u;
    NTSTATUS status;

    info = (KEY_VALUE_PARTIAL_INFORMATION *)ExAllocatePool2(POOL_FLAG_PAGED, room,
                                                            APPLE_HANDOVER_KEY_TAG);
    if (info == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlInitUnicodeString(&name, Name);
    status = ZwQueryValueKey(Key, &name, KeyValuePartialInformation, info, room, &length);
    if (status == STATUS_BUFFER_OVERFLOW ||
        (NT_SUCCESS(status) && (info->Type != Type || info->DataLength != Size)))
        status = STATUS_OBJECT_TYPE_MISMATCH;
    if (NT_SUCCESS(status))
        RtlCopyMemory(Data, info->Data, Size);
    ExFreePoolWithTag(info, APPLE_HANDOVER_KEY_TAG);
    return status;
}

#endif /* AURORA_COMMON_HANDOVER_KEY_H */
