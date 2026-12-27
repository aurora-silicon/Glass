/* SPDX-License-Identifier: MIT */
/* J813 N1 root port + endpoint register model shared by the offline PCIe
 * harnesses. No physical device access. Starts in Aura's handoff state: link
 * up, buses 0/1 routed, PERST released, Control BAR assigned.
 *
 * Faults (the case name): "hw-observed" holds PORT+0x804 bit 2 set, as seen
 * on J813 (N1-02/N1-03 drain timing); "advisory-stuck" holds every indicator
 * the measured Linux cycle does not require; "ltssm" never reaches L0;
 * "link" never sets PORT_STATUS RUN; "pad-readback" ignores the first PERST
 * assert; "endpoint-lost" has the root port and link up but the endpoint
 * silent until a PERST cycle (N1-09); "buses-cleared" starts with the root
 * secondary bus cleared; "held-reset" starts with PERST asserted and buses
 * cleared (N1-06 after quarantine); "endpoint-dead" never answers or trains;
 * "irq-no-address", "irq-no-map" and "irq-no-enable" do not take one register
 * of the interrupt routing, "irq-io" fails its write; the remaining names keep
 * their earlier meaning. Endpoint reads that cannot
 * be routed return all-ones and are counted; such writes abort the test. */
#ifndef CENTAURI_PCIE_MODEL_H
#define CENTAURI_PCIE_MODEL_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do {if(!(x)){fprintf(stderr,"line %d: %s\n",__LINE__,#x);exit(2);}}while(0)
enum { M_ECAM, M_PORT, M_PHY, M_PAD }; /* Same order as enum cen_pcie_space. */
struct model {
    uint32_t cfg[4][1024],port[4096],phy,pad;
    unsigned down,reset,flr,writes,d3hot,d0,pme,ignored_pad,lost,dark_reads;
    uint64_t now;
    const char *fault;
    void (*on_write)(struct model *,unsigned,unsigned,uint32_t,unsigned,uint32_t);
};
static int model_has(const struct model *m,const char *fault){return !strcmp(m->fault,fault);}
/* Endpoint configuration is reachable only with the link up and bus 1 routed. */
static int model_routed(const struct model *m){return !m->down && !m->lost && ((m->cfg[3][0x18/4]>>8)&255)==1;}
static void model_init(struct model *m,const char *fault) {
    unsigned i;
    memset(m,0,sizeof(*m));m->fault=fault;m->pad=3;
    m->cfg[3][0]=0x100c106b;m->cfg[3][0x34/4]=0x80;
    m->cfg[3][0x80/4]=0x10;m->cfg[3][0x90/4]=0x00100000;
    m->cfg[3][0x18/4]=0x00010100;
    m->port[0x80/4]=1;m->port[0x800/4]=1;
    for(i=0;i<3;i++) {
        m->cfg[i][0]=((0x1900+i+(i!=0))<<16)|0x106b;
        m->cfg[i][0x10/4]=0x80000004+i*0x200000;
        m->cfg[i][0x34/4]=0x40;m->cfg[i][0x40/4]=0x8001;
        m->cfg[i][0x80/4]=0xa010;m->cfg[i][0x84/4]=0x10000000;
        m->cfg[i][0xa0/4]=0x00800005;
    }
    if(model_has(m,"identity"))m->cfg[3][0]=0;
    if(model_has(m,"cap-loop"))m->cfg[0][0x40/4]=0x4001;
    if(model_has(m,"gpio"))m->pad|=1u<<21;
    if(model_has(m,"endpoint-lost") || model_has(m,"endpoint-dead") || !strncmp(fault,"relink-",7))m->lost=1;
    if(model_has(m,"buses-cleared"))m->cfg[3][0x18/4]=0;
    if(model_has(m,"held-reset")){m->pad=(m->pad&~15u)|2;m->down=1;m->cfg[3][0x18/4]=0;}
}
/* PERST is a fundamental reset: endpoint command, PM state, BARs and MSI
 * revert. */
static void model_endpoint_reset(struct model *m) {
    unsigned i;
    for(i=0;i<3;i++){m->cfg[i][0xa0/4]=0x00800005;m->cfg[i][0xa4/4]=m->cfg[i][0xa8/4]=m->cfg[i][0xac/4]=0;}
    for(i=0;i<3;i++){m->cfg[i][1]&=0xffff0000u;m->cfg[i][0x44/4]&=~3u;m->cfg[i][0x10/4]=4;m->cfg[i][0x14/4]=0;}
}
static uint32_t model_read(struct model *m,unsigned s,unsigned f,uint32_t off,unsigned width) {
    uint32_t value;int all=model_has(m,"advisory-stuck");
    CHECK((width==2 || width==4) && !(off&(width-1)));
    if(s==M_ECAM) {
        CHECK(f<4 && off<4096);
        if(f<3 && !model_routed(m)){m->dark_reads++;return width==2?0xffff:0xffffffffu;}
        value=m->cfg[f][off/4];
        if(f<3 && off==0x10 && value==0xffffffff)value=0xffff0004;
        if(f<3 && off==0x14 && value==0xffffffff && model_has(m,"bar-high-mask"))value=0xfffffffe;
        if(f==3 && off==0x728)
            value=m->down?(all?0x01:0x14):((m->port[0x80/4]&1) && !model_has(m,"ltssm") &&
                                           !model_has(m,"endpoint-dead")?0x11:0x0d);
        if(f<3 && off==0x84 && model_has(m,"no-flr"))value=0;
        if(f<3 && (off&~3u)==0x88 && model_has(m,"pending"))value|=0x00200000;
    } else if(s==M_PORT) {
        CHECK(off<0x4000);value=m->port[off/4];
        if(off==0x88)value=all?1:0;
        /* L2 entry needs PME_Turn_Off with the Control function in D3hot. */
        if(off==0x208)value=(m->pme && (m->cfg[0][0x44/4]&3)==3 && !all?0x40:0)|(!m->down || all?0x1000:0);
        if(off==0x804) {
            unsigned run=model_has(m,"link")?0:all?1:((m->port[0x800/4]&1) && !m->down);
            value=run|(!m->down || all || model_has(m,"hw-observed")?4:0);
        }
        if(off==0xa8)value=all?3:(m->down?0x10000:0);
        if(off==0x820)value=all?1:0;
    } else if(s==M_PHY) {
        value=m->phy;
        if(value&1)value|=4;
        if(value&2)value|=8;
        if(model_has(m,"phy"))value&=~4u;
    } else value=m->pad;
    return width==2?(value>>((off&2)*8))&0xffff:value;
}
static int model_write(struct model *m,unsigned s,unsigned f,uint32_t off,unsigned width,uint32_t v) {
    uint32_t *reg;
    CHECK((width==2 || width==4) && !(off&(width-1)));
    m->writes++;if(m->on_write)m->on_write(m,s,f,off,width,v);
    if(model_has(m,"io") && s==M_PORT && off==0x800)return -1;
    if(s==M_ECAM) {
        CHECK(f<4 && off<4096);CHECK(f==3 || model_routed(m));
        reg=&m->cfg[f][off/4];
        if(f<3 && off==0x88 && width==2 && (v&0x8000))m->flr++;
        if(f==0 && off==0x44 && width==2){if((v&3)==3)m->d3hot++;else if(!(v&3))m->d0++;}
        if(f==3 && off==0x20 && model_has(m,"window-readback"))return 0;
        if(f==1 && off==0xa4 && model_has(m,"msi-readback"))return 0;
        if(f==1 && off==0x10 && v==0x80200004 && model_has(m,"bar-readback"))return 0;
    } else if(s==M_PORT) {
        CHECK(off<0x4000);reg=&m->port[off/4];
        if(off==0x88 && v==0x11)m->pme=1;
        if(off==0x16c && model_has(m,"irq-no-address"))return 0;
        if(off==0x3800+4*31 && model_has(m,"irq-no-map")){*reg=0;return 0;}
        if(off==0x3800+4*31 && v && model_has(m,"irq-io"))return -1;
        if(off==0x124 && model_has(m,"irq-no-enable"))return 0;
    } else if(s==M_PHY)reg=&m->phy;
    else {
        reg=&m->pad;
        if((v&15)==2) {
            if(model_has(m,"pad-readback") && !m->ignored_pad){m->ignored_pad=1;return 0;}
            if(!model_has(m,"endpoint-dead"))m->lost=0; /* PERST revives a silent endpoint. */
            if(!m->down){m->down=1;m->reset++;model_endpoint_reset(m);}
        } else if((v&15)==3){m->down=0;m->pme=0;}
    }
    if(width==2){unsigned shift=(off&2)*8;*reg=(*reg&~(0xffffu<<shift))|(v<<shift);}else *reg=v;
    return 0;
}
#endif
