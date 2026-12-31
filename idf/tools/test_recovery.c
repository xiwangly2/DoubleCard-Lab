#include "net/recovery.h"
#include "net/portal_check.h"
#include <assert.h>
#include <stdio.h>
int main(void)
{
    const uint8_t ap[]={192,168,4,1}, sta[]={10,0,0,1};
    uint8_t mapped[]={0,0,0,0,0,0,0,0,0,0,255,255,192,168,4,1};
    assert(dc_ap_match(ap,4,ap) && dc_ap_match(mapped,16,ap));
    assert(!dc_ap_match(sta,4,ap) && !dc_ap_match(mapped,16,sta));
    mapped[0]=0x20;
    assert(!dc_ap_match(mapped,16,ap) && !dc_ap_match(mapped,12,ap));
    uint8_t packet[128]={0,7,1,0,0,1,0,0,0,0,0,0,3,'a','p','p',0,0,1,0,1};
    assert(dc_portal_answer(packet,21,sizeof(packet),ap)==37);
    assert(packet[7]==1 && memcmp(packet+33,ap,4)==0);
    assert(!dc_portal_answer(packet,37,sizeof(packet),ap));
    packet[2]=1;packet[7]=0;packet[18]=28;
    assert(dc_portal_answer(packet,21,sizeof(packet),ap)==21 && !packet[7]);
    packet[2]=1;packet[12]=0xc0;
    assert(!dc_portal_answer(packet,21,sizeof(packet),ap));
    assert(!dc_portal_answer(packet,5,sizeof(packet),ap));
    puts("PASS AP-only IPv4 and mapped IPv6 checks, portal DNS, malformed queries");
    dc_recovery_t s={0};
    assert(dc_tick(&s,1,true,false)==DC_NOOP);
    assert(dc_tick(&s,600000,false,false)==DC_NOOP);
    assert(dc_tick(&s,600001,false,false)==DC_OPEN);
    s.active=true;
    assert(dc_tick(&s,612000,true,false)==DC_NOOP);
    assert(dc_tick(&s,630001,true,false)==DC_CLOSE);
    s.active=false;
    assert(dc_tick(&s,640000,true,true)==DC_NOOP);
    assert(dc_tick(&s,644999,true,true)==DC_NOOP);
    assert(dc_tick(&s,645000,true,true)==DC_OPEN);
    s.active=true;
    assert(dc_tick(&s,646000,true,true)==DC_NOOP);
    assert(dc_tick(&s,680000,true,false)==DC_NOOP);
    assert(dc_tick(&s,1545000,false,false)==DC_CLOSE);
    s.active=false;
    assert(dc_tick(&s,1546000,false,false)==DC_NOOP);
    assert(dc_tick(&s,2145000,false,false)==DC_OPEN);
    s=(dc_recovery_t){.since=UINT32_MAX-2000};
    assert(dc_tick(&s,4000,false,false)==DC_NOOP);
    assert(dc_tick(&s,599000,false,false)==DC_OPEN);
    puts("PASS long outage, reconnect, physical button debounce, timeout, cooldown, timer wrap");
}
