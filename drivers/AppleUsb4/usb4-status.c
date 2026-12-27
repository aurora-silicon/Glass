/* SPDX-License-Identifier: MIT */
/*
 * usb4-status.exe - User-mode diagnostic & control utility for AppleUsb4.sys.
 * Self-contained ARM64 Windows console binary (kernel32.dll + ntdll.dll only, zero CRT).
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdarg.h>
#include <stdint.h>

#include "AppleUsb4Ioctl.h"

extern int __cdecl _vsnprintf(char *buf, size_t count, const char *fmt, va_list ap);

static void print_fmt(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) n = (int)(sizeof(buf) - 1);
    buf[n] = '\0';
    DWORD written = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), buf, (DWORD)n, &written, NULL);
}

static int str_eq(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a != *b) return 0;
        a++; b++;
    }
    return *a == *b;
}

static uint64_t parse_u64(const char *s)
{
    uint64_t base = 10;
    uint64_t v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        s += 2;
    }
    while (*s) {
        uint64_t d;
        if (*s >= '0' && *s <= '9') d = (uint64_t)(*s - '0');
        else if (base == 16 && *s >= 'a' && *s <= 'f') d = (uint64_t)(*s - 'a' + 10);
        else if (base == 16 && *s >= 'A' && *s <= 'F') d = (uint64_t)(*s - 'A' + 10);
        else break;
        v = v * base + d;
        s++;
    }
    return v;
}

static void mem_zero(void *p, size_t n)
{
    volatile uint8_t *b = (volatile uint8_t *)p;
    for (size_t i = 0; i < n; i++) b[i] = 0;
}

static const char *StateName(uint32_t s)
{
    switch (s) {
    case APPLE_USB4_STATE_OFF:        return "OFF";
    case APPLE_USB4_STATE_STARTING:   return "STARTING";
    case APPLE_USB4_STATE_RTKIT_UP:   return "RTKIT_UP";
    case APPLE_USB4_STATE_NHI_UP:     return "NHI_UP";
    case APPLE_USB4_STATE_LINK_UP:    return "LINK_UP";
    case APPLE_USB4_STATE_TUNNELS_UP: return "TUNNELS_UP";
    case APPLE_USB4_STATE_XDOMAIN:    return "XDOMAIN";
    case APPLE_USB4_STATE_ERROR:      return "ERROR";
    default: return "?";
    }
}

static const char *IommuModeName(uint8_t m)
{
    switch (m) {
    case APPLE_USB4_IOMMU_IDENTITY: return "IDENTITY";
    case APPLE_USB4_IOMMU_STRICT:   return "STRICT";
    case APPLE_USB4_IOMMU_BYPASS:   return "BYPASS";
    case APPLE_USB4_IOMMU_DISABLED: return "DISABLED";
    default: return "?";
    }
}

static const char *TbIpStateName(uint32_t s)
{
    switch (s) {
    case APPLE_USB4_TBIP_OFF:         return "OFF";
    case APPLE_USB4_TBIP_DISCOVERING: return "DISCOVERING";
    case APPLE_USB4_TBIP_LOGGING_IN:  return "LOGGING_IN";
    case APPLE_USB4_TBIP_CONNECTED:   return "CONNECTED";
    default: return "?";
    }
}

static void PrintStatus(HANDLE h)
{
    APPLE_USB4_STATUS_RESPONSE resp;
    APPLE_USB4_NET_STATUS_RESPONSE netResp;
    APPLE_USB4_DP_STATUS_RESPONSE dpResp;
    DWORD ret = 0, netRet = 0, dpRet = 0;
    mem_zero(&resp, sizeof(resp));
    mem_zero(&netResp, sizeof(netResp));
    mem_zero(&dpResp, sizeof(dpResp));
    if (!DeviceIoControl(h, IOCTL_APPLE_USB4_GET_STATUS, NULL, 0,
                         &resp, sizeof(resp), &ret, NULL)) {
        print_fmt("GET_STATUS failed: err=%lu\n", GetLastError());
        return;
    }
    int haveNet = DeviceIoControl(h, IOCTL_APPLE_USB4_GET_NET_STATUS, NULL, 0,
                                  &netResp, sizeof(netResp), &netRet, NULL) ? 1 : 0;
    int haveDp = DeviceIoControl(h, IOCTL_APPLE_USB4_GET_DP_STATUS, NULL, 0,
                                 &dpResp, sizeof(dpResp), &dpRet, NULL) ? 1 : 0;

    print_fmt("AppleUsb4 v%u chip=0x%x board=0x%x guest_mask=0x%x proxy_usb4=0x%x handoff=%u(%u secs) polls=%u\n",
              resp.Version, resp.ChipId, resp.BoardId, resp.GuestPortMask,
              haveNet ? netResp.ProxyUsb4PortMask : 0u,
              resp.HandoffValid, resp.HandoffSections, resp.PollTicks);
    print_fmt("  Policy: source=%s tbt_iommu=%s pcie_rebar=%s dram=0x%llx+%lluMiB\n",
              resp.PolicyFromHandoff ? "UEFI-AUCT" : "default",
              IommuModeName(resp.PolicyIommuMode),
              resp.PolicyRebarEnable ? "ON" : "OFF",
              (unsigned long long)resp.PolicyDramBase,
              (unsigned long long)(resp.PolicyDramSize / (1024ULL * 1024ULL)));

    for (uint32_t i = 0; i < APPLE_USB4_MAX_PORTS; i++) {
        const APPLE_USB4_PORT_STATUS *p = &resp.Ports[i];
        if (!p->Present) {
            print_fmt("  Port %u: [not guest-owned / proxy-reserved]\n", i);
            continue;
        }
        print_fmt("  Port %u%s: state=%s starts=%u last_err=0x%08x fail_stage=%u cable=0x%x drom=%uB\n",
                  p->PortIndex, (p->Present == 2u) ? " [PROXY-SHARED USB4-ONLY]" : "",
                  StateName(p->State), p->StartCount, p->LastError,
                  p->FailStage, p->CableInfo, p->DromLength);
        print_fmt("    ACIO : RTKit=v%u M3_STAT=0x%08x hops=%u DART=(0x%08x,0x%08x,0x%08x) faults=%u\n",
                  p->RtkitVersion, p->M3Stat, p->HopCount,
                  p->DartParams1, p->DartParams2, p->DartParams3, p->DartFaultCount);
        print_fmt("    Host : %04x:%04x usb4=0x%02x maxPort=%u lane=%u usb3=%u pcie=%u uuid=%08x-%08x-%08x-%08x\n",
                  p->HostVendorId, p->HostDeviceId, p->HostUsb4Version, p->HostMaxPort,
                  p->HostLanePort, p->HostUsb3Port, p->HostPciePort,
                  p->HostUuid[0], p->HostUuid[1], p->HostUuid[2], p->HostUuid[3]);
        print_fmt("    Link : up=%u speed=%u Gbps width=x%u bonded=%u lane_cap=0x%x cs0=0x%08x cs1=0x%08x\n",
                  p->LinkUp, p->LinkSpeedGbps, p->LinkWidth, p->LinkBonded,
                  p->LaneCapOffset, p->LaneCs0, p->LaneCs1);
        print_fmt("    Peer : present=%u xdomain=%u %04x:%04x usb4=0x%02x maxPort=%u usb3Up=%u pcieUp=%u uuid=%08x-%08x-%08x-%08x\n",
                  p->PeerPresent, p->PeerIsXDomain, p->PeerVendorId, p->PeerDeviceId,
                  p->PeerUsb4Version, p->PeerMaxPort, p->PeerUsb3UpPort, p->PeerPcieUpPort,
                  p->PeerUuid[0], p->PeerUuid[1], p->PeerUuid[2], p->PeerUuid[3]);
        print_fmt("    Tunn : usb3=%u pipe_usb4=%u pcie=%u pcie_link=%u ecam=(%08x/%08x) tx=%u rx=%u irqs=%u\n",
                  p->Usb3TunnelActive, p->PipeRoutedUsb4, p->PcieTunnelActive, p->PcieLinkUp,
                  p->PcieRootId, p->PcieDownstreamId, p->TxPackets, p->RxPackets, p->IrqCount);
        if (haveDp && dpResp.Ports[i].Present) {
            const APPLE_USB4_PORT_DP_STATUS *dp = &dpResp.Ports[i];
            print_fmt("    DP   : active=%u dpin=%u(adp=%u/%u) peerOut=%u/%u depth=%u route=0x%llx max=%uMbpsx%u bw=%u(%u/%u*%uM reqs=%u)\n",
                      dp->TunnelActive, dp->DpInIndex, (unsigned)dp->HostDpInPort, dp->HostDpInCount,
                      (unsigned)dp->PeerDpOutPort, dp->PeerDpOutCount, (unsigned)dp->PeerDepth,
                      (unsigned long long)dp->PeerRoute, dp->MaxLinkRateMbps, dp->MaxLanes,
                      (unsigned)dp->BwAllocMode, dp->BwAllocatedUnits, dp->BwEstimatedUnits,
                      dp->BwGranularityMbps, dp->BwRequestsHandled);
            print_fmt("           caps=(h=0x%08x p=0x%08x c=0x%08x) dpin=(sts=0x%x ctrl=0x%x ack=0x%x) fail=%u err=0x%08x\n",
                      dp->HostLocalCap, dp->PeerLocalCap, dp->CommonCap,
                      dp->DpinStatus, dp->DpinCtrl, dp->DpinAck, dp->FailStage, dp->LastError);
        }
        print_fmt("    IOMMU: req=%s active=%s on=%u levels=%u bypass_fb=%u mapped=%lluMiB faults=%u\n",
                  IommuModeName(p->IommuRequestedMode),
                  p->IommuActive ? IommuModeName(p->IommuActiveMode) : "IDLE",
                  (unsigned)p->IommuActive,
                  p->IommuActive ? (p->IommuFourLevel ? 4u : 3u) : 0u,
                  (unsigned)p->IommuBypassFallback, (unsigned long long)p->IommuMappedMiB,
                  p->IommuFaultCount);
        print_fmt("    eGPU : present=%u bdf=%02x:%02x.%u id=%04x:%04x class=0x%06x rebar_pol=%u cap=%u active=%u bar%u=%uMiB(max=%uMiB) base=0x%llx win64=0x%llx+%lluMiB\n",
                  (unsigned)p->EgpuPresent,
                  (unsigned)((p->EgpuBdf >> 8) & 0xFFu),
                  (unsigned)((p->EgpuBdf >> 3) & 0x1Fu),
                  (unsigned)(p->EgpuBdf & 0x7u),
                  (unsigned)p->EgpuVendorId, (unsigned)p->EgpuDeviceId,
                  p->EgpuClassCode, (unsigned)p->RebarPolicyEnabled,
                  (unsigned)p->EgpuRebarSupported, (unsigned)p->EgpuRebarActive,
                  (unsigned)p->EgpuRebarBarIndex, p->EgpuRebarBarSizeMiB,
                  p->EgpuRebarMaxSupportedMiB,
                  (unsigned long long)p->EgpuVramBarBase,
                  (unsigned long long)p->PortMmio64Base,
                  (unsigned long long)(p->PortMmio64Size / (1024ULL * 1024ULL)));
        if (haveNet && netResp.Ports[i].Present) {
            const APPLE_USB4_PORT_NET_STATUS *n = &netResp.Ports[i];
            print_fmt("    TBIP : state=%s nhiAdp=%u txHop=%u rxHop=%u e2e=%u peerNet=%u(stns=0x%x) login=(%u/%u) ring1=%u\n",
                      TbIpStateName(n->TbIpState), n->HostNhiPort, n->LocalTxHop, n->RemoteTxHop,
                      n->UseE2e, n->PeerHasNetwork, n->PeerPrtcstns, n->LoginSent, n->LoginReceived, n->Ring1Active);
            print_fmt("           mac=%02x:%02x:%02x:%02x:%02x:%02x peer=%02x:%02x:%02x:%02x:%02x:%02x ethTx=%llu(%lluB) ethRx=%llu(%lluB) drops=%llu\n",
                      n->LocalMac[0], n->LocalMac[1], n->LocalMac[2], n->LocalMac[3], n->LocalMac[4], n->LocalMac[5],
                      n->PeerMac[0], n->PeerMac[1], n->PeerMac[2], n->PeerMac[3], n->PeerMac[4], n->PeerMac[5],
                      (unsigned long long)n->EthTxPackets, (unsigned long long)n->EthTxBytes,
                      (unsigned long long)n->EthRxPackets, (unsigned long long)n->EthRxBytes,
                      (unsigned long long)n->RxDrops);
            print_fmt("           diag props=%u(%u dw) rx=(login:%u resp:%u logout:%u st:%u) loginRx=[%u r=0x%x s=0x%x hop=%u] respRx=[%u st=%u m0=0x%08x m1=0x%08x mlen=%u]\n",
                      n->PropsQueried, n->PropsLen,
                      n->LoginRxCount, n->LoginRespRxCount, n->LogoutRxCount, n->StatusRxCount,
                      n->DiagLoginRx[0], n->DiagLoginRx[1], n->DiagLoginRx[2], n->DiagLoginRx[3],
                      n->DiagLoginRespRx[0], n->DiagLoginRespRx[1], n->DiagLoginRespRx[2], n->DiagLoginRespRx[3],
                      n->DiagLoginRespMacLen);
        }
    }
}

static int run_cli(int argc, char **argv)
{
    HANDLE h = CreateFileA(APPLE_USB4_WIN32_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        print_fmt("Failed to open %s: err=%lu\n", APPLE_USB4_WIN32_DEVICE_NAME, GetLastError());
        return 1;
    }

    int rc = 0;
    if (argc <= 1 || str_eq(argv[1], "status")) {
        PrintStatus(h);
    } else if (str_eq(argv[1], "start") && argc >= 3) {
        APPLE_USB4_PORT_REQUEST req;
        mem_zero(&req, sizeof(req));
        req.PortIndex = (uint32_t)parse_u64(argv[2]);
        if (argc >= 4) req.CableInfoOverride = (uint32_t)parse_u64(argv[3]);
        DWORD ret = 0;
        if (!DeviceIoControl(h, IOCTL_APPLE_USB4_START, &req, sizeof(req), NULL, 0, &ret, NULL)) {
            print_fmt("START failed: err=%lu\n", GetLastError());
            rc = 1;
        }
        PrintStatus(h);
    } else if (str_eq(argv[1], "stop") && argc >= 3) {
        APPLE_USB4_PORT_REQUEST req;
        mem_zero(&req, sizeof(req));
        req.PortIndex = (uint32_t)parse_u64(argv[2]);
        DWORD ret = 0;
        if (!DeviceIoControl(h, IOCTL_APPLE_USB4_STOP, &req, sizeof(req), NULL, 0, &ret, NULL)) {
            print_fmt("STOP failed: err=%lu\n", GetLastError());
            rc = 1;
        }
        PrintStatus(h);
    } else if (str_eq(argv[1], "probe") && argc >= 3) {
        APPLE_USB4_PORT_REQUEST req;
        mem_zero(&req, sizeof(req));
        req.PortIndex = (uint32_t)parse_u64(argv[2]);
        DWORD ret = 0;
        if (!DeviceIoControl(h, IOCTL_APPLE_USB4_PROBE_LINK, &req, sizeof(req), NULL, 0, &ret, NULL)) {
            print_fmt("PROBE failed: err=%lu\n", GetLastError());
            rc = 1;
        }
        PrintStatus(h);
    } else if (str_eq(argv[1], "cfg-read") && argc >= 7) {
        APPLE_USB4_CFG_REQUEST req;
        APPLE_USB4_CFG_RESPONSE resp;
        mem_zero(&req, sizeof(req));
        mem_zero(&resp, sizeof(resp));
        req.PortIndex = (uint32_t)parse_u64(argv[2]);
        req.Route = parse_u64(argv[3]);
        req.Space = (uint8_t)parse_u64(argv[4]);
        req.AdapterPort = (uint8_t)parse_u64(argv[5]);
        req.Offset = (uint16_t)parse_u64(argv[6]);
        DWORD ret = 0;
        if (!DeviceIoControl(h, IOCTL_APPLE_USB4_CFG_READ, &req, sizeof(req), &resp, sizeof(resp), &ret, NULL)) {
            print_fmt("CFG_READ failed: err=%lu\n", GetLastError());
            rc = 1;
        } else {
            print_fmt("CFG_READ status=0x%08x value=0x%08x\n", resp.Status, resp.Value);
        }
    } else if (str_eq(argv[1], "cfg-write") && argc >= 8) {
        APPLE_USB4_CFG_REQUEST req;
        APPLE_USB4_CFG_RESPONSE resp;
        mem_zero(&req, sizeof(req));
        mem_zero(&resp, sizeof(resp));
        req.PortIndex = (uint32_t)parse_u64(argv[2]);
        req.Route = parse_u64(argv[3]);
        req.Space = (uint8_t)parse_u64(argv[4]);
        req.AdapterPort = (uint8_t)parse_u64(argv[5]);
        req.Offset = (uint16_t)parse_u64(argv[6]);
        req.Value = (uint32_t)parse_u64(argv[7]);
        DWORD ret = 0;
        if (!DeviceIoControl(h, IOCTL_APPLE_USB4_CFG_WRITE, &req, sizeof(req), &resp, sizeof(resp), &ret, NULL)) {
            print_fmt("CFG_WRITE failed: err=%lu\n", GetLastError());
            rc = 1;
        } else {
            print_fmt("CFG_WRITE status=0x%08x value=0x%08x\n", resp.Status, resp.Value);
        }
    } else if ((str_eq(argv[1], "apciec") || str_eq(argv[1], "apciec-bringup") ||
                str_eq(argv[1], "apciec-noee") || str_eq(argv[1], "apciec-ltssm")) && argc >= 3) {
        APPLE_USB4_PORT_REQUEST req;
        APPLE_USB4_APCIEC_DIAG d;
        mem_zero(&req, sizeof(req));
        mem_zero(&d, sizeof(d));
        req.PortIndex = (uint32_t)parse_u64(argv[2]);
        if (str_eq(argv[1], "apciec-bringup")) req.Flags = 1u;
        else if (str_eq(argv[1], "apciec-ltssm")) req.Flags = 3u;
        else if (str_eq(argv[1], "apciec-noee")) req.Flags = 5u;
        else req.Flags = 0u;
        if (argc >= 4) req.Flags = (uint32_t)parse_u64(argv[3]);
        DWORD ret = 0;
        if (!DeviceIoControl(h, IOCTL_APPLE_USB4_APCIEC_DIAG, &req, sizeof(req), &d, sizeof(d), &ret, NULL)) {
            print_fmt("APCIEC_DIAG failed: err=%lu\n", GetLastError());
            rc = 1;
        } else {
            print_fmt("APCIEC port=%u chip=0x%x run=%u stage=%u err=0x%x linkUp=%u bdfs=%u\n",
                      d.PortIndex, d.ChipId, d.BringupRun, d.BringupStage, d.BringupError,
                      d.PcieLinkUp, d.DiscoveredBdfCount);
            print_fmt("  PMGR   : cio=0x%08x pcie=0x%08x cio_pcie=0x%08x cio_usb=0x%08x\n",
                      d.Pmgr[0], d.Pmgr[1], d.Pmgr[2], d.Pmgr[3]);
            print_fmt("  RC     : 00=%08x 04=%08x 08=%08x 10=%08x 50=%08x 54=%08x 58=%08x 5c=%08x\n",
                      d.Rc[0], d.Rc[1], d.Rc[2], d.Rc[3], d.Rc[4], d.Rc[5], d.Rc[6], d.Rc[7]);
            print_fmt("  PORT0a : ltssm080=%08x clkrst0a8=%08x int100=%08x 130=%08x 140=%08x link208=%08x 2a0=%08x appclk800=%08x\n",
                      d.Port0[0], d.Port0[1], d.Port0[2], d.Port0[3], d.Port0[4], d.Port0[5], d.Port0[6], d.Port0[7]);
            print_fmt("  PORT0b : sts804=%08x 808=%08x ref810=%08x perst814=%08x 820=%08x rid828=%08x tun1088=%08x tun108c=%08x\n",
                      d.Port0[8], d.Port0[9], d.Port0[10], d.Port0[11], d.Port0[12], d.Port0[13], d.Port0[14], d.Port0[15]);
            print_fmt("  FABRIC : 00=%08x 04=%08x 08=%08x 10=%08x\n",
                      d.Fabric[0], d.Fabric[1], d.Fabric[2], d.Fabric[3]);
            print_fmt("  LTSSM  : 00=%08x 04=%08x 08=%08x 0c=%08x 10=%08x 14=%08x\n",
                      d.Ltssm[0], d.Ltssm[1], d.Ltssm[2], d.Ltssm[3], d.Ltssm[4], d.Ltssm[5]);
            print_fmt("  PCIADP : 00=%08x 04=%08x 08=%08x 0c=%08x 10=%08x 14=%08x\n",
                      d.PcieAdp[0], d.PcieAdp[1], d.PcieAdp[2], d.PcieAdp[3], d.PcieAdp[4], d.PcieAdp[5]);
            print_fmt("  ECAM0  : id=%08x cmd=%08x cls=%08x bus=%08x devctl78=%08x lnk80=%08x ltssm728=%08x dbi8bc=%08x\n",
                      d.Ecam0[0], d.Ecam0[1], d.Ecam0[2], d.Ecam0[3], d.Ecam0[4], d.Ecam0[5], d.Ecam0[6], d.Ecam0[7]);
            print_fmt("  ECAM0L : lnkcap7c=%08x lnkcap2_9c=%08x lnkctl2_a0=%08x portlnk710=%08x gen2_80c=%08x\n",
                      d.Ecam0Link[0], d.Ecam0Link[1], d.Ecam0LnkCtl2, d.Ecam0Link[2], d.Ecam0Link[3]);
            print_fmt("  ECAM1  : id=%08x cmd=%08x cls=%08x bus=%08x\n",
                      d.Ecam1[0], d.Ecam1[1], d.Ecam1[2], d.Ecam1[3]);
            print_fmt("  USB4RT : host(cs5=%08x cs6=%08x laneCs4=%08x laneHop9=%08x/%08x) peer(cs5=%08x cs6=%08x laneCs4=%08x laneHop9=%08x/%08x)\n",
                      d.HostRouterCs5, d.HostRouterCs6, d.HostLaneAdpCs4, d.HostLaneHop[0], d.HostLaneHop[1],
                      d.PeerRouterCs5, d.PeerRouterCs6, d.PeerLaneAdpCs4, d.PeerLaneHop[0], d.PeerLaneHop[1]);
            print_fmt("  USB4PC : host(cap=0x%x cs0=%08x cs1=%08x cs4=%08x hop8=%08x/%08x) peer(cap=0x%x cs0=%08x cs1=%08x cs4=%08x hop8=%08x/%08x)\n",
                      d.HostPcieCap, d.HostPcieCs0, d.HostPcieCs1, d.HostPcieAdpCs4, d.HostPcieHop[0], d.HostPcieHop[1],
                      d.PeerPcieCap, d.PeerPcieCs0, d.PeerPcieCs1, d.PeerPcieAdpCs4, d.PeerPcieHop[0], d.PeerPcieHop[1]);
            for (uint32_t i = 0; i < d.D2Count && i < 3u; i++) {
                print_fmt("  D2[%u]  : route=0x%llx id=%04x:%04x v0x%02x dl=%u up=%u (%u Gbps x%u) pcie=%u(%u->%u) usb3=%u(%u->%u)\n",
                          i, (unsigned long long)d.D2[i].Route,
                          (unsigned)d.D2[i].VendorId, (unsigned)d.D2[i].DeviceId,
                          (unsigned)d.D2[i].Usb4Version,
                          (unsigned)d.D2[i].ParentDownLane, (unsigned)d.D2[i].UpLane,
                          (unsigned)d.D2[i].LinkSpeedGbps, (unsigned)d.D2[i].LinkWidth,
                          (unsigned)d.D2[i].PcieTunnelActive, (unsigned)d.D2[i].ParentPcieDown, (unsigned)d.D2[i].PcieUp,
                          (unsigned)d.D2[i].Usb3TunnelActive, (unsigned)d.D2[i].ParentUsb3Down, (unsigned)d.D2[i].Usb3Up);
            }
            for (uint32_t i = 0; i < d.DiscoveredBdfCount && i < 16u; i++) {
                uint16_t bdf = d.DiscoveredBdfs[i];
                print_fmt("  BDF[%u] : %02x:%02x.%u id=%08x cls=%08x extra=%08x\n",
                          i, (unsigned)((bdf >> 8) & 0xFFu), (unsigned)((bdf >> 3) & 0x1Fu),
                          (unsigned)(bdf & 0x7u), d.DiscoveredIds[i], d.DiscoveredClass[i], d.DiscoveredExtra[i]);
            }
        }
    } else if ((str_eq(argv[1], "dp-diag") ||
                str_eq(argv[1], "dp-cnt") || str_eq(argv[1], "peer-cfg") ||
                str_eq(argv[1], "pcie-cnt") || str_eq(argv[1], "usb3-cnt")) && argc >= 3) {
        APPLE_USB4_PORT_REQUEST req;
        APPLE_USB4_DP_DIAG d;
        mem_zero(&req, sizeof(req));
        mem_zero(&d, sizeof(d));
        req.PortIndex = (uint32_t)parse_u64(argv[2]);
        if (str_eq(argv[1], "dp-cnt")) req.Flags = 2u;
        else if (str_eq(argv[1], "peer-cfg")) req.Flags = 3u;
        else if (str_eq(argv[1], "pcie-cnt")) req.Flags = 4u;
        else if (str_eq(argv[1], "usb3-cnt")) req.Flags = 5u;
        else req.Flags = 0u;
        DWORD ret = 0;
        if (!DeviceIoControl(h, IOCTL_APPLE_USB4_DP_DIAG, &req, sizeof(req), &d, sizeof(d), &ret, NULL)) {
            print_fmt("DP_DIAG failed: err=%lu\n", GetLastError());
            rc = 1;
        } else {
            print_fmt("DP_DIAG port=%u active=%u flags=%u rcfg=%d\n", d.PortIndex, d.TunnelActive, d.Flags, d.RouterCfgRc);
            print_fmt("  RTR_CS5/6   : host=(%08x,%08x) peer=(%08x,%08x)\n",
                      d.HostRouterCs5, d.HostRouterCs6, d.PeerRouterCs5, d.PeerRouterCs6);
            print_fmt("  DPIN[00..1C]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                      d.DpinRegs[0], d.DpinRegs[1], d.DpinRegs[2], d.DpinRegs[3],
                      d.DpinRegs[4], d.DpinRegs[5], d.DpinRegs[6], d.DpinRegs[7]);
            print_fmt("  DPIN[20..3C]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                      d.DpinRegs[8], d.DpinRegs[9], d.DpinRegs[10], d.DpinRegs[11],
                      d.DpinRegs[12], d.DpinRegs[13], d.DpinRegs[14], d.DpinRegs[15]);
            print_fmt("  HOST_TMU    : cs0=%08x cs1=%08x cs2=%08x cs3=%08x (b2b=%08x_%08x)\n",
                      d.HostTmuCs[0], d.HostTmuCs[1], d.HostTmuCs[2], d.HostTmuCs[3],
                      d.HostTmuLocalTime[1], d.HostTmuLocalTime[0]);
            print_fmt("  PEER_TMU    : cs0=%08x cs1=%08x cs2=%08x cs3=%08x (b2b=%08x_%08x) cs4..7=(%08x %08x %08x %08x)\n",
                      d.PeerTmuCs[0], d.PeerTmuCs[1], d.PeerTmuCs[2], d.PeerTmuCs[3],
                      d.PeerTmuLocalTime[1], d.PeerTmuLocalTime[0],
                      d.PeerTmuOffset[0], d.PeerTmuOffset[1], d.PeerTmuOffset[2], d.PeerTmuOffset[3]);
            print_fmt("  VID_HOP     : host=%08x:%08x peer=%08x:%08x enSt=%08x/%08x clrSt=%08x rdSt=%08x/%08x\n",
                      d.HostVidHop[0], d.HostVidHop[1], d.PeerVidHop[0], d.PeerVidHop[1],
                      d.CounterEnableStatus[0], d.CounterEnableStatus[1],
                      d.CounterClearStatus,
                      d.CounterReadStatus[0], d.CounterReadStatus[1]);
            print_fmt("  PEER_PRE_CNT: (%08x,%08x,%08x)\n",
                      d.PeerPreCnt[0], d.PeerPreCnt[1], d.PeerPreCnt[2]);
            print_fmt("  PEER_VID_CNT: t0=(%08x,%08x,%08x) t1=(%08x,%08x,%08x) delta=(%u,%u,%u)\n",
                      d.PeerVidCnt0[0], d.PeerVidCnt0[1], d.PeerVidCnt0[2],
                      d.PeerVidCnt1[0], d.PeerVidCnt1[1], d.PeerVidCnt1[2],
                      d.PeerVidCnt1[0] - d.PeerVidCnt0[0],
                      d.PeerVidCnt1[1] - d.PeerVidCnt0[1],
                      d.PeerVidCnt1[2] - d.PeerVidCnt0[2]);
            print_fmt("  PDF_ERRS    : count=%u", d.PdfErrCount);
            for (uint32_t e = 0u; e < 8u && e < d.PdfErrCount; e++) {
                print_fmt(" [r=%x w2=%08x h=%08x]", d.PdfErrLog[e][0], d.PdfErrLog[e][1], d.PdfErrLog[e][2]);
            }
            print_fmt("\n");
            print_fmt("  HOST_DP_CS  : %08x %08x %08x %08x %08x | %08x %08x %08x %08x %08x\n",
                      d.HostDpCs[0], d.HostDpCs[1], d.HostDpCs[2], d.HostDpCs[3], d.HostDpCs[4],
                      d.HostDpCs[5], d.HostDpCs[6], d.HostDpCs[7], d.HostDpCs[8], d.HostDpCs[9]);
            print_fmt("  PEER_DP_CS  : %08x %08x %08x %08x %08x | %08x %08x %08x %08x %08x\n",
                      d.PeerDpCs[0], d.PeerDpCs[1], d.PeerDpCs[2], d.PeerDpCs[3], d.PeerDpCs[4],
                      d.PeerDpCs[5], d.PeerDpCs[6], d.PeerDpCs[7], d.PeerDpCs[8], d.PeerDpCs[9]);
        }
    } else {
        print_fmt("Usage: usb4-status [status | start <port> [cable_hex] | stop <port> | probe <port> | dp-diag <port> | dp-cnt <port> | pcie-cnt <port> | usb3-cnt <port> | peer-cfg <port> | apciec <port> | apciec-bringup <port> | apciec-noee <port> | apciec-ltssm <port> | cfg-read <port> <route> <space> <adp> <off> | cfg-write <port> <route> <space> <adp> <off> <val>]\n");
    }

    CloseHandle(h);
    return rc;
}

void mainCRTStartup(void)
{
    char cmdBuf[1024];
    char *argv[16];
    int argc = 0;
    const char *src = GetCommandLineA();
    size_t i = 0;
    while (src && src[i] && i < sizeof(cmdBuf) - 1) {
        cmdBuf[i] = src[i];
        i++;
    }
    cmdBuf[i] = '\0';

    char *p = cmdBuf;
    while (*p && argc < 16) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        if (*p == '"') {
            p++;
            argv[argc++] = p;
            while (*p && *p != '"') p++;
            if (*p == '"') *p++ = '\0';
        } else {
            argv[argc++] = p;
            while (*p && *p != ' ' && *p != '\t') p++;
            if (*p) *p++ = '\0';
        }
    }
    ExitProcess((UINT)run_cli(argc, argv));
}
