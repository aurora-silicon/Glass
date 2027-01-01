/* SPDX-License-Identifier: MIT */
/* The register that tells where the hypervisor put the device tree. */
#pragma once
#define ARM64_SYSREG(op0, op1, crn, crm, op2) 0
#define _ReadStatusReg(r) (r)
