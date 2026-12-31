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
    dc_opened(&s,600001,false,false);
    assert(dc_tick(&s,612000,true,false)==DC_NOOP);
    assert(dc_tick(&s,630001,true,false)==DC_CLOSE);
    s.active=false;
    assert(dc_tick(&s,640000,true,true)==DC_NOOP);
    assert(dc_tick(&s,644999,true,true)==DC_NOOP);
    assert(dc_tick(&s,645000,true,true)==DC_NOOP);
    assert(dc_tick(&s,645000,true,false)==DC_MANUAL);
    dc_opened(&s,645000,true,false);
    assert(dc_tick(&s,680000,true,false)==DC_NOOP);
    assert(dc_tick(&s,1545000,false,false)==DC_CLOSE);
    s.active=false;
    assert(dc_tick(&s,1546000,false,false)==DC_NOOP);
    assert(dc_tick(&s,2145000,false,false)==DC_OPEN);
    s=(dc_recovery_t){.since=UINT32_MAX-2000};
    assert(dc_tick(&s,4000,false,false)==DC_NOOP);
    assert(dc_tick(&s,599000,false,false)==DC_OPEN);
    s=(dc_recovery_t){0};
    assert(dc_tick(&s,50,true,true)==DC_NOOP);
    assert(dc_tick(&s,4900,true,false)==DC_NOOP);
    assert(dc_tick(&s,5000,true,true)==DC_NOOP);
    assert(dc_tick(&s,14999,true,true)==DC_NOOP);
    assert(dc_tick(&s,15000,true,true)==DC_HELP);
    dc_opened(&s,15000,true,true);
    assert(dc_tick(&s,15500,true,true)==DC_NOOP);
    assert(dc_tick(&s,16000,true,false)==DC_NOOP);
    s.opened=150000; // a failed trial must not reset the physical timeout
    assert(dc_tick(&s,194999,false,false)==DC_NOOP);
    assert(dc_tick(&s,195000,false,false)==DC_CLOSE);
    s.active=false;
    assert(dc_tick(&s,795000,false,false)==DC_OPEN);
    dc_opened(&s,795000,false,false);
    assert(!s.help && !s.manual);
    assert(dc_tick(&s,810000,false,true)==DC_NOOP);
    assert(dc_tick(&s,820010,false,false)==DC_HELP);
    dc_opened(&s,820010,true,true);
    s.manual=false;s.opened=850000;
    assert(dc_tick(&s,880000,true,false)==DC_CLOSE);
    assert(dc_route_allowed(true,true,true,false,"/network/scan"));
    assert(dc_route_allowed(true,true,false,true,"/network/replace"));
    assert(dc_route_allowed(false,false,true,false,"/api/v1/inbox"));
    assert(!dc_route_allowed(false,true,true,false,"/api/v1/status"));
    assert(!dc_route_allowed(true,true,false,true,"/network/start"));
    assert(!dc_route_allowed(true,true,true,false,"/network/profiles"));
    assert(!dc_route_allowed(true,false,false,true,"/network/profiles"));
    assert(!dc_route_allowed(true,true,true,false,"/network/replace"));
    const char *deny[]={"/sms","/api/v1/inbox","/api/v1/sms","/config","/save","/ota","/at","/network/../log","/query","/rules"};
    for(size_t i=0;i<sizeof(deny)/sizeof(deny[0]);++i) {
        assert(!dc_route_allowed(true,true,true,false,deny[i]));
        assert(!dc_route_allowed(true,false,false,true,deny[i]));
    }
    puts("PASS OWE physical-only trigger, bounded lifetime, route isolation, rollback and grace");
    puts("PASS long outage, reconnect, physical button debounce, timeout, cooldown, timer wrap");
}
