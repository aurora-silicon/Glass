/* SPDX-License-Identifier: MIT */
/* Register-level reset/drain acceptance model; no physical device access.
 * Built against the current core, or (without CEN_ADV_PORT_IDLE) against the
 * shipped dfeede0 core as a negative control that only reports the outcome. */
#include "CentauriPcieCore.h"
#include "centauri-pcie-model.h"
static void print_write(struct model *m,unsigned s,unsigned f,uint32_t off,unsigned width,uint32_t v) {
    (void)m;printf("{\"event\":\"write\",\"space\":%u,\"function\":%u,\"offset\":%u,\"width\":%u,\"value\":%u}\n",s,f,off,width,v);
}
static int readio(void *p,enum cen_pcie_space s,unsigned f,uint32_t off,unsigned width,uint32_t *v) {
    *v=model_read(p,(unsigned)s,f,off,width);return 0;
}
static int writeio(void *p,enum cen_pcie_space s,unsigned f,uint32_t off,unsigned width,uint32_t v) {
    return model_write(p,(unsigned)s,f,off,width,v);
}
static void delay(void *p,unsigned us){((struct model *)p)->now+=us;}
#ifdef CEN_ADV_PORT_IDLE
static uint64_t now(void *p){return ((struct model *)p)->now;}
static int named(const char *a,const char *b){return !strcmp(a,b);}
/* BUS.md I1-I5: where the port and the functions send their interrupts. */
#define MEMORY(f) (0x20000000u+(f)*0x400u)
static int routes(unsigned s,uint32_t off,uint32_t v) {
    return s==M_PORT && ((off==0x124 && (v&1)) || (v && (off==0x16c || (off>=0x3800 && off<0x3c00))));
}
static void watch_route(struct model *m,unsigned s,unsigned f,uint32_t off,unsigned width,uint32_t v) {
    print_write(m,s,f,off,width,v);
    /* The port cycle clears the routing. Only a port that was asked for an
     * interrupt gets one, and never while the function could raise it. */
    if(routes(s,off,v)){CHECK(!strncmp(m->fault,"irq",3));CHECK(!(m->cfg[1][0xa0/4]&0x00010000));}
}
static void check_msi(const struct model *m,unsigned f,uint32_t address,uint32_t data) {
    CHECK(m->cfg[f][0xa4/4]==address && !m->cfg[f][0xa8/4] && (m->cfg[f][0xac/4]&0xffff)==data);
    CHECK(m->cfg[f][0xa0/4]&0x00010000);
}
static void check_route(const struct model *m,const struct cen_pcie *p,int on) {
    unsigned i;
    CHECK(p->irq_on==(on?1u:0u) && !!(p->advisory&CEN_ADV_NO_IRQ)==(p->irq && !on));
    CHECK(m->port[0x16c/4]==(on?CEN_MSI_ADDRESS:0) && (m->port[0x124/4]&1)==(on?1u:0u));
    for(i=0;on && i<32;i++)CHECK(m->port[0x3800/4+i]==0x80000000u);
    /* Control and Bluetooth keep their memory pages whatever Wi-Fi does. */
    check_msi(m,0,MEMORY(0),0xa5a0);check_msi(m,2,MEMORY(2),0xa7a0);
    if(on)check_msi(m,1,CEN_MSI_ADDRESS,0);else check_msi(m,1,MEMORY(1),0xa6a0);
}
static unsigned relinks, pulses;
static int pulse(void *context) {
    struct model *m=context;
    CHECK(m->down && (m->pad&15)==2 && !m->dark_reads && !m->cfg[3][0x18/4]);
    CHECK(!pulses++);
    return named(m->fault,"owner-error")?-1:0;
}
/* Aura's guest relink as the hypervisor performs it: SMC N1 reset and port
 * sequence, buses restored, Control BAR assigned, endpoint in cold ROM. */
static int relink(void *p,uint32_t info[4]) {
    struct model *m=p;
    if(named(m->fault,"relink-unsupported")){info[0]=(uint32_t)-2;info[1]=0;return 1;}
    info[0]=0;info[1]=1;relinks++;
    if(named(m->fault,"relink-fail")){info[2]=(uint32_t)-5;info[3]=2;m->pad=(m->pad&~15u)|2;m->down=1;return -1;}
    m->lost=0;m->down=0;m->reset++;model_endpoint_reset(m);m->pad=(m->pad&~15u)|3;
    m->cfg[3][0x18/4]=0x00010100;m->cfg[0][0x10/4]=0x80000004;info[2]=0;info[3]=1;return 0;
}
#endif
int main(int argc,char **argv) {
    struct model *m=calloc(1,sizeof(*m));struct cen_pcie p;
#ifdef CEN_ADV_PORT_IDLE
    struct cen_pcie_io io={m,readio,writeio,delay,now,NULL};unsigned i,before;uint64_t start;
#else
    struct cen_pcie_io io={m,readio,writeio,delay};
#endif
    int result;const char *c;
    CHECK(argc==2 && m);c=argv[1];memset(&p,0,sizeof(p));
    model_init(m,c);m->on_write=print_write;
#ifdef CEN_ADV_PORT_IDLE
    m->on_write=watch_route;if(!strncmp(c,"irq",3))p.irq=1;
    if(!strncmp(c,"relink-",7))io.relink=relink;
    if(!strncmp(c,"owner-",6)){
        p.reset_held=pulse;
        if(!named(c,"owner-live")){m->pad=2;m->down=1;m->cfg[3][0x18/4]=0;}
    }
#endif
    result=cen_pcie_init(&p,&io);
#ifndef CEN_ADV_PORT_IDLE
    if(!result)result=cen_pcie_cycle(&p);
    printf("{\"case\":\"%s\",\"result\":\"legacy\",\"cycle\":%d,\"resets\":%u,\"down\":%u,\"clamped\":%u}\n",
           c,result,m->reset,m->down,p.clamped);
    free(m);return 0;
#else
    if(named(c,"identity") || named(c,"gpio") || named(c,"cap-loop") ||
       named(c,"bar-high-mask") || named(c,"window-readback")) {
        CHECK(result!=0);goto done;
    }
    if(named(c,"endpoint-dead")) {
        /* Recovery cannot train the link: fail at LTSSM with PERST released,
         * then the release path's global drain asserts it again. */
        CHECK(result!=0 && p.recovery==1 && p.snapped && p.snap[15]==UINT32_MAX && p.failed &&
              p.ready && !p.clamped && !m->down && p.step==56 && m->dark_reads==2);
        CHECK(cen_pcie_quiet(&p,-1)==0 && m->down);goto done;
    }
    if(named(c,"owner-error")) {
        CHECK(result!=0 && pulses==1 && m->down && !m->dark_reads && p.ready);
        CHECK(cen_pcie_quiet(&p,-1)==0 && m->down && !m->dark_reads);
        goto done;
    }
    if(named(c,"owner-reset")) {
        CHECK(result==0 && p.recovery==2 && pulses==1 && !m->dark_reads && model_routed(m));
        CHECK(!p.msi_multi && cen_pcie_cold(&p)==0);
    } else if(named(c,"relink-ok")) {
        /* EL2 brought the endpoint back: no in-driver cycle, two probe reads. */
        CHECK(result==0 && p.step==6 && p.relinked==3 && !p.recovery && p.snapped && p.snap[15]==UINT32_MAX);
        CHECK(m->dark_reads==2 && !m->down && model_routed(m) && relinks==1 && p.relink_info[1]==1 && !p.relink_info[2]);
    } else if(named(c,"endpoint-lost") || named(c,"buses-cleared") || named(c,"held-reset") ||
              named(c,"relink-fail") || named(c,"relink-unsupported")) {
        CHECK(p.relinked==(named(c,"relink-fail")?2u:named(c,"relink-unsupported")?1u:0u));
        CHECK(relinks==(named(c,"relink-fail")?1u:0u));
        /* Recovered by the measured cycle without touching the silent endpoint:
         * skip even the identity probes with PERST asserted. */
        CHECK(result==0 && p.step==6 && p.recovery==2 && p.snapped && p.snap[15]==UINT32_MAX);
        CHECK(m->dark_reads==(named(c,"held-reset")?0u:2u) && !m->down && model_routed(m) && m->d3hot==0 && m->d0==1);
        CHECK(p.snap[1]==(named(c,"buses-cleared") || named(c,"held-reset")?0u:0x00010100u));
        CHECK(p.snap[14]==(named(c,"held-reset")?0x00000002u:0x00000003u));
    } else CHECK(result==0 && p.step==6 && !p.recovery && !p.snapped && !p.relinked && !m->dark_reads);
    /* Cold certificate straight after admission; refused once BME is set. */
    CHECK(cen_pcie_cold(&p)==0);
    m->cfg[0][1]|=4;CHECK(cen_pcie_cold(&p)!=0);m->cfg[0][1]&=~4u;
    before=m->reset;i=m->d0;start=m->now;result=cen_pcie_cycle(&p);
    if(named(c,"phy")) {
        /* Before PERST release: reset stays asserted and claimed. */
        CHECK(result!=0 && p.failed && m->down && p.clamped && p.step==52);goto done;
    }
    if(named(c,"io")){CHECK(result!=0 && p.failed && !m->down && p.step==41);goto done;}
    if(named(c,"link") || named(c,"ltssm")) {
        /* After PERST release: software must not claim reset; the next
         * global drain asserts it again without touching the endpoint. */
        CHECK(result!=0 && p.failed && !m->down && !p.clamped && p.step==(named(c,"link")?55u:56u));
        m->fault="success";before=m->reset;
        CHECK(cen_pcie_quiet(&p,-1)==0 && m->down && m->reset==before+1);goto done;
    }
    if(named(c,"pad-readback")) {
        CHECK(result!=0 && p.failed && p.clamped && !m->down && p.step==43);
        m->fault="success";
        /* A repeated drain rewrites PERST instead of only rechecking it. */
        CHECK(cen_pcie_quiet(&p,-1)==0 && m->down && m->reset==1 && !p.advisory);goto done;
    }
    CHECK(result==0 && m->reset==before+1 && !m->down && !p.clamped && p.step==59);
    CHECK(m->d3hot==1 && m->d0==i+1 && m->pme==0 && m->dark_reads==(p.snapped && (p.snap[14]&15u)!=2u?2u:0u));
    if(named(c,"hw-observed"))CHECK(p.advisory==CEN_ADV_PORT_IDLE);
    else if(named(c,"advisory-stuck")) {
        /* Every advisory wait ran to its timeout, bounded in model time:
         * 1.8 s of advisory waits plus fixed delays and poll granularity. */
        CHECK(p.advisory==0x3ffu && m->now-start>=1800000 && m->now-start<=1950000);
    } else CHECK(p.advisory==0);
    if(named(c,"bar-readback"))m->cfg[1][0x10/4]=0x88000004;
    for(i=0;i<3;i++) {
        result=cen_pcie_prepare(&p,i,MEMORY(i));
        if(i==1 && named(c,"irq-io")) {
            /* The register bus itself failed: the function stays silent. */
            CHECK(result!=0 && p.failed && !(m->cfg[i][0xa0/4]&0x00010000) && !(m->cfg[i][1]&4));goto done;
        }
        if(i==1 && (named(c,"msi-readback") || named(c,"bar-readback"))) {
            CHECK(result!=0 && !(m->cfg[i][1]&4));goto done;
        }
        CHECK(result==0);
    }
    check_route(m,&p,named(c,"irq"));
    if(named(c,"irq")) {
        /* The firmware boot cycles the port once more: nothing is left of the
         * routing until the function is prepared again, and each time the port
         * is asked anew whether it takes it. */
        static const char *const next[]={"irq","irq-no-map","irq"};unsigned n;
        for(n=0;n<3;n++) {
            m->fault=next[n];CHECK(cen_pcie_cycle(&p)==0 && !m->port[0x16c/4] && !m->port[0x3800/4]);
            if(n==2)m->cfg[1][0xa0/4]|=0x00010000; /* Left on by whoever had it before. */
            for(i=0;i<3;i++)CHECK(cen_pcie_prepare(&p,i,MEMORY(i))==0);
            check_route(m,&p,n!=1);
        }
    }
    /* A radio stop never certifies its DMA and never resets the function: bus
     * mastering and MSI go off for that radio only, its sibling and the link
     * stay up. The engine would stop the other radio the same way; the platform
     * core does not ask for it after the first refusal. */
    before=m->reset;result=cen_pcie_quiet(&p,1);
    CHECK(result!=0 && m->flr==0 && !(m->cfg[1][1]&4) && !(m->cfg[1][p.msi[1]/4]&0x10000));
    CHECK((m->cfg[2][1]&4) && (m->cfg[2][p.msi[2]/4]&0x10000) && !m->down && !p.clamped);
    CHECK(p.failed==(named(c,"pending")?1u:0u));
    if(!p.failed) {
        CHECK(cen_pcie_quiet(&p,2)!=0 && m->flr==0 && !p.failed);
        CHECK(!(m->cfg[2][1]&4) && !(m->cfg[2][p.msi[2]/4]&0x10000));
    }
    CHECK(m->reset==before);CHECK(cen_pcie_quiet(&p,-1)==0 && m->down && cen_pcie_cold(&p)!=0);
done:
    CHECK(pulses==(named(c,"owner-reset") || named(c,"owner-error") ? 1u : 0u));
    printf("{\"case\":\"%s\",\"result\":\"passed\",\"writes\":%u,\"resets\":%u,\"flr\":%u,"
           "\"advisory\":%u,\"step\":%u,\"model_us\":%llu}\n",c,m->writes,m->reset,m->flr,
           p.advisory,p.step,(unsigned long long)m->now);
    free(m);return 0;
#endif
}
