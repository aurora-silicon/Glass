/* SPDX-License-Identifier: MIT */
#ifndef APPLE_J313_SHARED_RESOURCES_H
#define APPLE_J313_SHARED_RESOURCES_H

/*
 * J313 MCA0 needs the first PMGR and AP GPIO pages. KBBL and SPI3 retain
 * their original ranges. ACPI QWordMemory has no ShareDisposition field,
 * so all three FDOs must request sharing before PnP assigns resources.
 * The PMGR and pinctrl bases come from the T8103 device tree reg properties.
 * The page size is the resource window published by Mu MCA0.asl.
 * Never modify the raw or translated start lists.
 */
#define APPLE_J313_PMGR_BASE 0x23B700000ULL
#define APPLE_J313_GPIO_BASE 0x23C100000ULL
#define APPLE_J313_MCA_WINDOW 0x1000U

typedef struct {
    ULONG Index; /* Memory ordinal, ignoring IRQs and private descriptors. */
    ULONGLONG Base;
    ULONG Length;
    BOOLEAN Shared;
} APPLE_J313_RANGE;

static VOID
AppleJ313ShareResources(WDFIORESREQLIST Requirements,
                        const APPLE_J313_RANGE *Ranges, ULONG RangeCount)
{
    ULONG config;

    for (config = 0; config < WdfIoResourceRequirementsListGetCount(Requirements);
         ++config) {
        WDFIORESLIST list = WdfIoResourceRequirementsListGetIoResList(Requirements, config);
        ULONG positions[3];
        ULONG index, ordinal = 0, matched = 0;

        /* Only a complete, fixed J313 signature qualifies. Do not broaden
         * sharing to a different layout or a movable/alternative range. */
        if (list == NULL || RangeCount > RTL_NUMBER_OF(positions))
            continue;
        for (index = 0; index < WdfIoResourceListGetCount(list); ++index) {
            const IO_RESOURCE_DESCRIPTOR *desc = WdfIoResourceListGetDescriptor(list, index);
            const APPLE_J313_RANGE *range;

            if (desc == NULL || desc->Type == CmResourceTypeMemoryLarge)
                break;
            if (desc->Type != CmResourceTypeMemory)
                continue;
            if ((desc->Option & IO_RESOURCE_ALTERNATIVE) != 0)
                break;
            if (matched == RangeCount || ordinal++ != Ranges[matched].Index)
                continue;
            range = &Ranges[matched];
            if ((ULONGLONG)desc->u.Memory.MinimumAddress.QuadPart != range->Base ||
                (ULONGLONG)desc->u.Memory.MaximumAddress.QuadPart !=
                    range->Base + range->Length - 1 ||
                desc->u.Memory.Length != range->Length)
                break;
            positions[matched++] = index;
        }
        if (matched != RangeCount || index != WdfIoResourceListGetCount(list))
            continue;

        for (index = 0; index < RangeCount; ++index) {
            IO_RESOURCE_DESCRIPTOR copy;
            if (!Ranges[index].Shared)
                continue;
            copy = *WdfIoResourceListGetDescriptor(list, positions[index]);
            if (copy.ShareDisposition != CmResourceShareShared) {
                copy.ShareDisposition = CmResourceShareShared;
                WdfIoResourceListUpdateDescriptor(list, &copy, positions[index]);
            }
        }
    }
}

#endif
