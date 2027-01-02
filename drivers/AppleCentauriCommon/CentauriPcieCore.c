/* SPDX-License-Identifier: MIT */
/* J813 exclusive-controller reset engine. See BUS.md for ownership contract. */
#include "CentauriPcieCore.h"
#include <string.h>
static int rd(struct cen_pcie *p,enum cen_pcie_space s,unsigned f,uint32_t r,unsigned n,uint32_t *v) {
    return p->io.read(p->io.context,s,f,r,n,v);
}
static int wr(struct cen_pcie *p,enum cen_pcie_space s,unsigned f,uint32_t r,unsigned n,uint32_t v) {
    return p->io.write(p->io.context,s,f,r,n,v);
}
static int checked_write(struct cen_pcie *p,unsigned f,uint32_t reg,unsigned bytes,uint32_t value,uint32_t mask) {
    uint32_t readback;
    return wr(p,CEN_ECAM,f,reg,bytes,value) || rd(p,CEN_ECAM,f,reg,bytes,&readback) ||
        ((readback^value)&mask)?-1:0;
}
static int bridge_open(struct cen_pcie *p) {
    return checked_write(p,3,0x18,4,0x00010100,0x00ffffff) ||
        checked_write(p,3,0x20,4,0x80508000,0xfff0fff0) ||
        checked_write(p,3,0x24,4,0x0000fff0,0xfff0fff0) ||
        checked_write(p,3,4,2,6,7)?-1:0;
}
static int change(struct cen_pcie *p,enum cen_pcie_space s,unsigned f,uint32_t r,uint32_t clear,uint32_t set) {
    uint32_t v;if(rd(p,s,f,r,4,&v))return -1;return wr(p,s,f,r,4,(v&~clear)|set);
}
/* -1: timed out, -2: transport error. With now_us the bound is wall time, so
 * a host that rounds short sleeps up to a timer tick cannot stretch it. */
static int waitbits(struct cen_pcie *p,enum cen_pcie_space s,unsigned f,uint32_t r,unsigned n,uint32_t mask,uint32_t want,unsigned us) {
    uint32_t v;uint64_t i,start=p->io.now_us?p->io.now_us(p->io.context):0;
    for(i=0;;i+=100) {
        if(rd(p,s,f,r,n,&v))return -2;
        p->last=v;if((v&mask)==want)return 0;
        if(p->io.now_us?p->io.now_us(p->io.context)-start>=us:i+100>=us)return -1;
        p->io.delay_us(p->io.context,100);
    }
}
/* A wait the measured Linux sequence does not require: record a timeout. */
static int soft(struct cen_pcie *p,int result,uint32_t bit) {
    if(result==-1){p->advisory|=bit;return 0;}
    return result;
}
static int cap(struct cen_pcie *p,unsigned f,unsigned id,uint16_t *out) {
    uint32_t next,v;uint64_t seen=0;*out=0;
    if(rd(p,CEN_ECAM,f,0x34,4,&next))return -1;next&=255;
    while(next) {
        uint64_t bit;
        if(next<0x40 || next>0xfc || (next&3))return -1;
        bit=UINT64_C(1)<<(next/4);if(seen&bit)return -1;seen|=bit;
        if(rd(p,CEN_ECAM,f,next,4,&v))return -1;
        if((v&255)==id){if(*out)return -1;*out=(uint16_t)next;}
        next=(v>>8)&255;
    }
    return 0;
}
static int identify(struct cen_pcie *p,unsigned f) {
    uint32_t id; if(rd(p,CEN_ECAM,f,0,4,&id))return -1;
    if(f==0)return id==0x1900106b || id==0x1901106b?0:-1;
    if(f==1)return id==0x1902106bu?0:-1;
    if(f==2)return id==0x1903106bu || id==0x1181106bu?0:-1;
    return -1;
}
static int assign(struct cen_pcie *p,unsigned f) {
    uint32_t old,high=0,mask,high_mask=UINT32_MAX,size,command;unsigned wide;
    if(identify(p,f) || cap(p,f,1,&p->pm[f]) || cap(p,f,5,&p->msi[f]) ||
       cap(p,f,0x10,&p->pcie[f]) || !p->msi[f] || !p->pcie[f] ||
       p->pm[f]>0xf8 || p->msi[f]>0xe8 || p->pcie[f]>0xec)return -1;
    if(rd(p,CEN_ECAM,f,4,2,&command) || checked_write(p,f,4,2,command&~7u,7) || rd(p,CEN_ECAM,f,0x10,4,&old))return -1;
    if(old&1 || ((old&6)!=0 && (old&6)!=4))return -1;wide=(old&6)==4;
    if(wide && rd(p,CEN_ECAM,f,0x14,4,&high))return -1;
    if(wr(p,CEN_ECAM,f,0x10,4,UINT32_MAX) || (wide && wr(p,CEN_ECAM,f,0x14,4,UINT32_MAX)) ||
       rd(p,CEN_ECAM,f,0x10,4,&mask) || (wide && rd(p,CEN_ECAM,f,0x14,4,&high_mask)))return -1;
    /* Restore the probe before validating or assigning the owned aperture. */
    if(wr(p,CEN_ECAM,f,0x10,4,old) || (wide && wr(p,CEN_ECAM,f,0x14,4,high)))return -1;
    size=~(mask&~15u)+1;
    if(high_mask!=UINT32_MAX || (mask&15)!=(old&15) || !size || (size&(size-1)) ||
       size>0x200000 || size<(f?0x4000u:0x10000u))return -1;
    p->bars[f][0]=(0x80000000u+f*0x200000u)|(old&15);p->bars[f][1]=0;p->bar_size[f]=size;
    if(checked_write(p,f,0x10,4,p->bars[f][0],UINT32_MAX) ||
       (wide && checked_write(p,f,0x14,4,0,UINT32_MAX)) || checked_write(p,f,4,2,2,7))return -1;
    return 0;
}
/* Root port and port-logic state only; never the endpoint. Order:
 * root cmd/status, buses, memory window, link ctl/status, LTSSM debug,
 * port LTSSMCTL, LINKSTS, STATUS, APPCLK, PERST ctl, PIPE, 0x820, 0x13c,
 * PHY, GPIO pad, endpoint identity as read. Unreadable entries stay ~0. */
static void snapshot(struct cen_pcie *p,uint16_t exp,uint32_t endpoint) {
    static const uint32_t port[]={0x80,0x208,0x804,0x800,0x82c,0xa8,0x820,0x13c};
    const uint32_t root[]={4,0x18,0x20,(uint32_t)exp+0x10,0x728};
    unsigned i,n=0;uint32_t v;
    for(i=0;i<16;i++)p->snap[i]=UINT32_MAX;
    for(i=0;i<5;i++,n++)if(!rd(p,CEN_ECAM,3,root[i],4,&v))p->snap[n]=v;
    for(i=0;i<8;i++,n++)if(!rd(p,CEN_PORT,0,port[i],4,&v))p->snap[n]=v;
    if(!rd(p,CEN_PHY,0,0,4,&v))p->snap[n]=v;
    n++;if(!rd(p,CEN_PAD,0,0,4,&v))p->snap[n]=v;
    p->snap[15]=endpoint;p->snapped=1;
}
static int cycle(struct cen_pcie *p,int (*reset_held)(void *));
int cen_pcie_init(struct cen_pcie *p,const struct cen_pcie_io *io) {
    uint32_t id,link;uint16_t exp;
    if(!p || !io || !io->read || !io->write || !io->delay_us || p->ready)return -1;
    p->io=*io;p->step=1;p->msi_multi=0;p->irq_on=0;p->link_power=0;p->link_ltr=0;
    if(rd(p,CEN_ECAM,3,0,4,&id))return -1;p->last=id;
    if((id&0xffff)!=0x106b || (id>>16)<0x1000 || (id>>16)>0x10ff)return -1;
    p->step=2;if(rd(p,CEN_PAD,0,0,4,&p->pad) || (p->pad&(1u<<21)))return -1;
    p->step=3;if(cap(p,3,0x10,&exp) || !exp || rd(p,CEN_ECAM,3,exp+0x12,2,&link))return -1;
    /* Linux uses one lane when the width is not valid (link down). */
    p->last=link;link=(link>>4)&63;p->lanes=link && link<=16?(1u<<link)-1:1;
    /* A confirmed PERST clamp already tells us the endpoint cannot answer. */
    int held=(p->pad&15u)==2u;
    p->step=4;id=UINT32_MAX;
    if(!held && rd(p,CEN_ECAM,0,0,4,&id))return -1;
    p->last=id;
    if(held || identify(p,0)) {
        /* Aura hands off with the link up, but on J813 the endpoint has
         * stopped answering by the time Windows starts this driver (N1-09),
         * and an earlier quarantine leaves it held in reset. Record the
         * root state, then bring the link up with the measured cycle. With
         * link_up clear the cycle never touches endpoint configuration
         * before LTSSM L0 and the bridge restore. A failed recovery keeps
         * ready set so the release path's global drain reasserts PERST. */
        snapshot(p,exp,id);
        /* Prefer EL2: on N1-09 the in-driver PERST cycle could not retrain
         * the link, while Aura's handoff sequence brings it up from cold.
         * On a clamped NV2 restart the bus has already checked EL2. */
        int alive=0;
        if(p->io.relink) {
            int r=p->io.relink(p->io.context,p->relink_info);
            p->relinked=r==0?3u:r>0?1u:2u;
            if(!r){p->step=4;if(rd(p,CEN_ECAM,0,0,4,&id))return -1;p->last=id;alive=!identify(p,0);}
        }
        if(!alive) {
            p->recovery=1;p->ready=1;p->link_up=0;
            if(cycle(p,held?p->reset_held:NULL))return -1;
            p->recovery=2;p->ready=0;p->step=4;
        }
    }
    if(identify(p,0) || cap(p,0,1,&p->pm[0]) || cap(p,0,5,&p->msi[0]) ||
       cap(p,0,0x10,&p->pcie[0]) || !p->msi[0] || !p->pcie[0])return -1;
    /* This bus, not pci.sys, owns buses 0/1 and the 32-bit memory aperture. */
    p->link_up=1;
    p->step=5;if(checked_write(p,3,4,2,0,7) || bridge_open(p) || assign(p,0))return -1;
    p->step=6;p->ready=1;return 0;
}
/* First extended capability with this ID, 0 when there is none. Bounded: a
 * chain that loops or leaves configuration space is an error. */
static int ext_cap(struct cen_pcie *p,unsigned f,unsigned id,uint16_t *out) {
    uint32_t at=0x100,v;unsigned n;*out=0;
    for(n=0;at && n<(0x1000-0x100)/8;n++) {
        if(at<0x100 || at>0xff0 || (at&3) || rd(p,CEN_ECAM,f,at,4,&v))return -1;
        if(!v || v==UINT32_MAX)return n?-1:0;
        if((v&0xffff)==id){*out=(uint16_t)at;return 0;}
        at=v>>20;
    }
    return at?-1:0;
}
/* One field of a register, required to read back. */
static int field(struct cen_pcie *p,unsigned f,uint32_t r,unsigned n,uint32_t mask,uint32_t v) {
    uint32_t old;
    return rd(p,CEN_ECAM,f,r,n,&old) || checked_write(p,f,r,n,(old&~mask)|v,mask)?-1:0;
}
/* T_POWER_ON of one side; its fourth scale is reserved, see link_power_on. */
static unsigned power_on_us(uint32_t caps) {
    static const unsigned scale[]={2,10,100,0};
    return ((caps>>19)&31)*scale[(caps>>16)&3];
}
/* LTR_L1.2_THRESHOLD, value and scale fields of L1SS Control 1, rounded up. */
static uint32_t l12_threshold(unsigned us) {
    uint64_t ns=(uint64_t)us*1000,unit=1;unsigned scale=0;
    while(scale<5 && ns>0x3ff*unit){unit*=32;scale++;}
    ns=(ns+unit-1)/unit;return (uint32_t)(ns>0x3ff?0x3ff:ns)<<16 | (uint32_t)scale<<29;
}
/* Off, endpoint before root (PCIe 7.5.3.7), L1 before its substates (5.5.4).
 * Every register is tried even when one fails, and link_power then stays set
 * so the next reset tries again. Function 3 comes last. */
static int link_power_off(struct cen_pcie *p) {
    unsigned f;int bad=0;
    for(f=0;f<4;f++)if(p->link_exp[f])bad|=field(p,f,p->link_exp[f]+0x10u,2,f==3?3:0x103,0);
    if(p->link_l1ss[0])bad|=field(p,0,p->link_l1ss[0]+8u,4,0xf,0);
    if(p->link_l1ss[1])bad|=field(p,3,p->link_l1ss[1]+8u,4,0xf,0);
    /* The endpoint stops reporting before the port stops listening. */
    if((p->link_ltr&1) && p->link_exp[0])bad|=field(p,0,p->link_exp[0]+0x28u,2,0x400,0);
    if((p->link_ltr&8) && p->link_exp[3])bad|=field(p,3,p->link_exp[3]+0x28u,2,0x400,0);
    if(!bad)p->link_ltr=0;
    p->link_power=bad?p->link_power|CEN_LINK_L1:0;return bad?-1:0;
}
/* One endpoint function's share of link_power. */
static int link_function(struct cen_pcie *p,unsigned f) {
    uint16_t exp=p->link_exp[f];
    if(!exp)return 0;
    if((p->link_ltr&(1u<<f)) && field(p,f,exp+0x28u,2,0x400,0x400))return -1;
    return field(p,f,exp+0x10u,2,0x103,p->link_power&CEN_LINK_CLOCK?0x102:2);
}
static int link_power_on(struct cen_pcie *p) {
    uint32_t v,id,link[2]={0},caps[2],latency=0,accept=UINT32_MAX,ctl2,common;unsigned f,state,ltr=0,clock=1,us;
    uint16_t link_exp[4]={0},link_l1ss[2]={0};
    /* Every present function and the root port: L1 is a property of the link. */
    for(f=0;f<4;f++) {
        uint16_t exp;
        if(rd(p,CEN_ECAM,f,0,4,&id))return -1;
        if(f && f<3 && (id&0xffff)==0xffff)continue;
        if((f<3 && identify(p,f)) || cap(p,f,0x10,&exp) || !exp || exp>0xd4)return -1;
        if(rd(p,CEN_ECAM,f,exp+0xcu,4,&v))return -1;
        if(!(v&0x800))return 1;
        link[f==3]=v;us=(v>>15)&7;us=us==7?65:1u<<us;if(us>latency)latency=us;
        if(f<3 && !(v&(1u<<18)))clock=0;
        if(rd(p,CEN_ECAM,f,exp+4u,4,&v))return -1;
        us=(v>>9)&7;if(f<3 && us!=7 && (1u<<us)<accept)accept=1u<<us;
        if(rd(p,CEN_ECAM,f,exp+0x24u,4,&v))return -1;
        /* Function 0 switches it for the chip; the bit is reserved in the others. */
        if((v&0x800) && (!f || f==3))ltr|=1u<<f;
        link_exp[f]=exp;
    }
    if(latency>accept)return 1;
    if(ext_cap(p,0,0x1e,&link_l1ss[0]) || ext_cap(p,3,0x1e,&link_l1ss[1]))return -1;
    memcpy(p->link_exp,link_exp,sizeof(link_exp));
    memcpy(p->link_l1ss,link_l1ss,sizeof(link_l1ss));
    p->link_caps[0]=link[0];p->link_caps[1]=link[1];
    /* Preserve prior p->link_ltr across link_power_off(p) so re-invocation
     * cleanly disables DevCtl2 LTR before reprogramming or on error. */
    if(link_power_off(p))return -1;
    state=CEN_LINK_L1;
    if(p->link_l1ss[0] && p->link_l1ss[1]) {
        if(rd(p,CEN_ECAM,0,p->link_l1ss[0]+4u,4,&caps[0]) || rd(p,CEN_ECAM,3,p->link_l1ss[1]+4u,4,&caps[1]))return -1;
        p->link_caps[2]=caps[0];p->link_caps[3]=caps[1];
        v=caps[0]&caps[1];if(!(v&0x10))v=0;
        /* L1.2 needs latency reports from function 0 to the root port, and
         * power-on times in a defined scale. */
        if((ltr&9)!=9 || ((caps[0]>>16)&3)==3 || ((caps[1]>>16)&3)==3)v&=~5u;
        if(v&5) {
            uint16_t ltr_cap=0;
            if(ext_cap(p,0,0x18,&ltr_cap))return -1;
            /* PERST clears function 0's LTR max-latency limits (Ext Cap 0x18 + 0x04)
             * to 0, preventing L1.2 entry; program default 3.145 ms (0x1003/0x1003)
             * before enabling L1.2 so L1.2 survives PERST across all SoCs. */
            if(ltr_cap && field(p,0,ltr_cap+4u,4,0x1fff1fffu,0x10031003u))return -1;
            f=power_on_us(caps[1])>power_on_us(caps[0]);
            ctl2=((caps[f]>>16)&3)|((caps[f]>>16)&0xf8);
            common=(caps[0]>>8)&255;if(((caps[1]>>8)&255)>common)common=(caps[1]>>8)&255;
            /* 2 us to power off, 4 us in L1.2, then the way back. */
            us=2+4+common+power_on_us(caps[f]);
            if(field(p,3,p->link_l1ss[1]+0xcu,4,0xfb,ctl2) || field(p,0,p->link_l1ss[0]+0xcu,4,0xfb,ctl2) ||
               field(p,3,p->link_l1ss[1]+8u,4,0xff00,common<<8) ||
               field(p,3,p->link_l1ss[1]+8u,4,0xe3ff0000u,l12_threshold(us)) ||
               field(p,0,p->link_l1ss[0]+8u,4,0xe3ff0000u,l12_threshold(us)))return -1;
        }
        /* Root first: an endpoint may report only to a port that listens. */
        if(ltr&8) {
            p->link_ltr=ltr;
            if(field(p,3,p->link_exp[3]+0x28u,2,0x400,0x400))return -1;
        }
        v&=15;
        if(v && (field(p,3,p->link_l1ss[1]+8u,4,0xf,v) || field(p,0,p->link_l1ss[0]+8u,4,0xf,v)))return -1;
        state|=(v&8?CEN_LINK_L1_1:0)|(v&4?CEN_LINK_L1_2:0);
    }
    p->link_power=state|(clock?CEN_LINK_CLOCK:0);
    if(field(p,3,p->link_exp[3]+0x10u,2,3,2))return -1;
    for(f=0;f<3;f++)if(link_function(p,f))return -1;
    return 0;
}
int cen_pcie_link_power(struct cen_pcie *p,int on) {
    int result;
    if(!p || !p->ready || p->failed || p->clamped || !p->link_up)return -1;
    if(!on)return p->link_power?link_power_off(p):0;
    result=link_power_on(p);
    if(result<0)(void)link_power_off(p);
    return result;
}
#define DO(x) do {if((x)){p->failed=1;return -1;}}while(0)
/* Teardown half of the measured J813 Linux port cycle (centauri_port.c).
 * The drain certificate is PERST asserted with GPIO readback plus the root
 * port's command and secondary bus cleared with readback: the endpoint can
 * neither issue nor receive TLPs. The link/port indicators that Linux waits
 * for without requiring them are recorded in p->advisory, never required;
 * on J813, PORT+0x804 bit 2 did not clear in time on hardware. */
static int clamp(struct cen_pcie *p) {
    unsigned f;uint32_t command;
    p->advisory=0;
    if(p->clamped)goto verify;
    p->step=40;
    /* PERST clears the endpoint's side only; a root port left in L1 with
     * substates would wait for a clock request the reset endpoint never makes. */
    if(p->link_up && p->link_power && link_power_off(p)){p->advisory|=CEN_ADV_LINK_POWER;p->link_power=0;}
    for(f=0;p->link_up && f<3;f++)if(!identify(p,f)) {
        DO(rd(p,CEN_ECAM,f,4,2,&command));DO(checked_write(p,f,4,2,command&~4u,4));
    }
    /* Linux places the Control function in D3hot before PME_Turn_Off. */
    if(p->link_up && p->pm[0] && !identify(p,0)) {
        DO(wr(p,CEN_ECAM,0,p->pm[0]+4,2,0x103));p->io.delay_us(p->io.context,10000);
    }
    p->step=41;
    DO(change(p,CEN_PORT,0,0x800,0,0x100));DO(wr(p,CEN_PORT,0,0x88,4,0x11));
    DO(soft(p,waitbits(p,CEN_PORT,0,0x88,4,1,0,500000),CEN_ADV_PME_ACK));
    DO(soft(p,waitbits(p,CEN_PORT,0,0x208,4,0x40,0x40,500000),CEN_ADV_L2));
    /* Endpoint configuration accesses cease here until LTSSM is back in L0. */
    p->link_up=0;p->step=42;
    DO(checked_write(p,3,4,2,0,7));DO(checked_write(p,3,0x18,4,0,0x00ffffff));
    DO(change(p,CEN_PHY,0,0,0x80000000u,0));
    /* Claim reset before writing it: the write may land even if it reports
     * an error. A repeated drain rewrites PERST rather than only rechecking. */
    p->clamped=1;
verify:
    p->step=43;
    DO(wr(p,CEN_PAD,0,0,4,(p->pad&~15u)|2));
    DO(waitbits(p,CEN_PAD,0,0,4,15,2,1000));
    p->step=44;
    DO(soft(p,waitbits(p,CEN_PORT,0,0x804,4,4,0,50000),CEN_ADV_PORT_IDLE));
    DO(soft(p,waitbits(p,CEN_PORT,0,0x820,4,0x1ff,0,100000),CEN_ADV_PORT_DRAIN));
    DO(change(p,CEN_PORT,0,0x13c,0,0x100));
    DO(soft(p,waitbits(p,CEN_ECAM,3,0x728,4,0x3f,0x14,200000),CEN_ADV_LTSSM_DOWN));
    DO(soft(p,waitbits(p,CEN_PORT,0,0x208,4,0x1000,0,200000),CEN_ADV_LINK_DOWN));
    return 0;
}
static int cycle(struct cen_pcie *p,int (*reset_held)(void *)) {
    static const uint32_t reset[][2]={{0x88,0x110},{0x100,UINT32_MAX},{0x148,UINT32_MAX},
        {0x210,UINT32_MAX},{0x80,0},{0x84,0},{0x104,0xfffffff0},{0x124,0x100},
        {0x16c,0},{0x13c,0},{0x800,0x00100100},{0x808,0x001001ff},{0x82c,0x00010000}};
    static const uint32_t tune[][2]={{0x130,0x03020000},{0x140,0x10},{0x144,0x00253770},{0x21c,0},{0x834,0},{0x83c,0}};
    unsigned i;uint32_t v;
    if(!p || !p->ready || p->failed)return -1;
    DO(clamp(p));
    if(reset_held)DO(reset_held(p->io.context));
    p->step=50;DO(rd(p,CEN_PHY,0,0,4,&v)); /* Linux posts this PHY read. */
    DO(soft(p,waitbits(p,CEN_PORT,0,0xa8,4,3,0,10000),CEN_ADV_PIPE_IDLE));
    DO(change(p,CEN_PORT,0,0x82c,0,1u<<24));
    DO(soft(p,waitbits(p,CEN_PORT,0,0xa8,4,p->lanes<<16,p->lanes<<16,20000),CEN_ADV_PIPE_LANES));
    DO(change(p,CEN_PORT,0,0x82c,0,1u<<16));p->io.delay_us(p->io.context,10);
    DO(change(p,CEN_PORT,0,0x82c,1,0));p->io.delay_us(p->io.context,10);
    DO(change(p,CEN_PORT,0,0x82c,1u<<24,0));DO(change(p,CEN_PORT,0,0x13c,0x100,0));
    DO(change(p,CEN_PHY,0,0,0x80000000u,0));
    DO(change(p,CEN_PHY,0,0,0x400,0));DO(change(p,CEN_PHY,0,0,0x200,0));
    DO(change(p,CEN_PHY,0,0,0,0x10));DO(change(p,CEN_PHY,0,0,1,0));DO(change(p,CEN_PHY,0,0,2,0));
    DO(wr(p,CEN_PORT,0,0x100,4,UINT32_MAX));DO(change(p,CEN_PORT,0,0x800,1,0));
    DO(soft(p,waitbits(p,CEN_PORT,0,0x804,4,1,0,200000),CEN_ADV_RUN_CLEAR));
    p->step=51;DO(change(p,CEN_PHY,0,0,0x80000000u,0));
    for(i=0;i<sizeof(reset)/sizeof(reset[0]);i++)DO(wr(p,CEN_PORT,0,reset[i][0],4,reset[i][1]));
    for(i=0;i<16;i++)DO(wr(p,CEN_PORT,0,0x3000+4*i,4,0));
    if(p->t6050) {
        for(i=0;i<3;i++)DO(wr(p,CEN_PORT,0,0x3000+4*i,4,0x80000100u+i));
    }
    for(i=0;i<256;i++)DO(wr(p,CEN_PORT,0,0x3800+4*i,4,0));
    for(i=0;i<sizeof(tune)/sizeof(tune[0]);i++) {
        uint32_t val=(p->t8152 && tune[i][0]==0x130)?0x208u:tune[i][1];
        DO(wr(p,CEN_PORT,0,tune[i][0],4,val));
    }
    DO(change(p,CEN_PORT,0,0x800,0,1));p->io.delay_us(p->io.context,10);
    p->step=52;DO(change(p,CEN_PHY,0,0,0,1));DO(waitbits(p,CEN_PHY,0,0,4,4,4,50000));
    p->step=53;DO(change(p,CEN_PHY,0,0,0,2));DO(waitbits(p,CEN_PHY,0,0,4,8,8,50000));
    DO(change(p,CEN_PHY,0,0,0x10,0));p->io.delay_us(p->io.context,100);
    DO(change(p,CEN_PHY,0,0,0,0x200));DO(change(p,CEN_PHY,0,0,0,0x400));p->io.delay_us(p->io.context,100);
    DO(change(p,CEN_PORT,0,0x82c,0,1));
    p->step=54;
    p->clamped=0; /* A write may take effect even if its transport reports an error. */
    DO(wr(p,CEN_PAD,0,0,4,(p->pad&~15u)|3));
    p->io.delay_us(p->io.context,100);DO(rd(p,CEN_PHY,0,0,4,&v));
    DO(soft(p,waitbits(p,CEN_PORT,0,0xa8,4,3,0,20000),CEN_ADV_PIPE_RELEASE));
    p->step=55;
    DO(change(p,CEN_PORT,0,0x82c,1u<<16,0));DO(waitbits(p,CEN_PORT,0,0x804,4,1,1,200000));
    DO(change(p,CEN_PORT,0,0x800,0x100,0));
    DO(rd(p,CEN_ECAM,3,0x8bc,4,&v));DO(wr(p,CEN_ECAM,3,0x8bc,4,v^1));
    DO(change(p,CEN_ECAM,3,0x80,0,0x400));DO(change(p,CEN_PHY,0,0,0,0x80000000u));
    p->step=56;
    DO(change(p,CEN_PORT,0,0x80,0,1));DO(waitbits(p,CEN_ECAM,3,0x728,4,0x3f,0x11,2000000));
    p->io.delay_us(p->io.context,100000);
    p->step=57;DO(bridge_open(p));p->link_up=1;
    p->step=58;DO(assign(p,0));
    /* Linux returns the Control function to D0 after restoring it. */
    if(p->pm[0]){DO(wr(p,CEN_ECAM,0,p->pm[0]+4,2,0));p->io.delay_us(p->io.context,10000);}
    /* A board reset returns to ROM. Only the later firmware cycle
     * transitions from the single boot vector to 32 IPC vectors. */
    p->msi_multi=reset_held?0u:1u;
    p->step=59;return 0;
}
int cen_pcie_cycle(struct cen_pcie *p) {
    return cycle(p,NULL);
}
/* Cold certificate without a port cycle: link up, the Control function
 * identifies, and every present function has bus mastering clear. With ROM
 * stage 0 (checked by the caller) this is the state the measured Linux driver
 * starts from; it cycles the port only at ROM stage 4. On J813 a cycle at
 * stage 0, straight after Aura's handoff/relink, does not retrain (N1-11). */
int cen_pcie_cold(struct cen_pcie *p) {
    unsigned f;uint32_t id,command;
    if(!p || !p->ready || p->failed || p->clamped || !p->link_up || identify(p,0))return -1;
    for(f=0;f<3;f++) {
        if(rd(p,CEN_ECAM,f,0,4,&id))return -1;
        if(f && (id&0xffff)==0xffff)continue;
        if(identify(p,f) || rd(p,CEN_ECAM,f,4,2,&command) || (command&4))return -1;
    }
    return 0;
}
/* All 32 vectors to interrupt 0 of the port (BUS.md I3): 0 routed, 1 the port
 * did not take it, <0 transport error. */
static int route(struct cen_pcie *p) {
    unsigned i;uint32_t v;
    if(wr(p,CEN_PORT,0,0x16c,4,CEN_MSI_ADDRESS) || rd(p,CEN_PORT,0,0x16c,4,&v))return -1;
    if(v!=CEN_MSI_ADDRESS)return 1;
    for(i=0;i<32;i++) {
        if(wr(p,CEN_PORT,0,0x3800+4*i,4,0x80000000u) || rd(p,CEN_PORT,0,0x3800+4*i,4,&v))return -1;
        if(v!=0x80000000u)return 1;
    }
    if(change(p,CEN_PORT,0,0x124,0,1) || rd(p,CEN_PORT,0,0x124,4,&v))return -1;
    return v&1?0:1;
}
int cen_pcie_prepare(struct cen_pcie *p,unsigned f,uint64_t address) {
    uint32_t flags,command,data=0xa5a0u+0x100u*f;uint16_t m;
    if(!p || !p->ready || p->failed || p->clamped || f>2 || address>UINT64_C(0xffffffff))return -1;
    DO(assign(p,f));m=p->msi[f];DO(rd(p,CEN_ECAM,f,m+2,2,&flags));
    if(!(flags&0x80))return -1;
    DO(checked_write(p,f,m+2,2,flags&~0x71u,0x71));
    /* The function's own MSIs are off here, so none meets a half-set route. */
    if(f && f==p->irq) {
        int r=route(p);DO(r<0);
        p->irq_on=r==0;
        if(r) {
            p->advisory|=CEN_ADV_NO_IRQ;
            DO(change(p,CEN_PORT,0,0x124,1,0));DO(wr(p,CEN_PORT,0,0x16c,4,0));
        }
        else{address=CEN_MSI_ADDRESS;data=0;}
    }
    DO(checked_write(p,f,m+4,4,(uint32_t)address,UINT32_MAX));DO(checked_write(p,f,m+8,4,0,UINT32_MAX));
    /* Linux: data 0xa5a0 + 0x100 * f. After the port cycle MME is 5 regardless
     * of the advertised count (only enable must read back; MME may clamp). The
     * Alpha firmware raises data-path vectors (data-tx 3, data-rx 8), so a
     * single vector with data 0 diverged exactly where Windows aborted.
     * Routed to the port the data is the first vector, so 0. */
    DO(checked_write(p,f,m+12,2,data,0xffff));
    DO(checked_write(p,f,m+2,2,(flags&~0x70u)|(p->msi_multi?0x50u:0u)|1u,p->msi_multi?1u:0x71u));
    DO(rd(p,CEN_ECAM,f,m+2,2,&flags));p->msi_flags[f]=(uint16_t)flags;
    if(p->pm[f]){DO(wr(p,CEN_ECAM,f,p->pm[f]+4,2,0));p->io.delay_us(p->io.context,10000);}
    DO(rd(p,CEN_ECAM,f,4,2,&command));DO(checked_write(p,f,4,2,command|6,7));return 0;
}
/* Function -1 drains the whole chip through PERST. A single radio only loses bus
 * mastering and MSI, and its pending transactions run out. This driver does not
 * take that as proof that its DMA has ended, so the result is always -1 and the
 * caller keeps the memory until the chip drain. The radio gets no function
 * reset: its firmware is still running, and on J815 the function did not
 * identify 100 ms after one. */
int cen_pcie_quiet(struct cen_pcie *p,int function) {
    unsigned f;uint32_t control,flags;uint16_t exp;
    if(!p || !p->ready)return -1;
    if(function<0)return clamp(p);
    f=(unsigned)function;if(f<1 || f>2 || p->failed || p->clamped || identify(p,f))return -1;
    exp=p->pcie[f];if(!exp)return -1;
    DO(rd(p,CEN_ECAM,f,4,2,&control));DO(wr(p,CEN_ECAM,f,4,2,control&~4u));
    if(p->msi[f]){DO(rd(p,CEN_ECAM,f,p->msi[f]+2,2,&flags));DO(wr(p,CEN_ECAM,f,p->msi[f]+2,2,flags&~1u));}
    DO(waitbits(p,CEN_ECAM,f,exp+10,2,0x20,0,1000000));
    return -1;
}
#undef DO
