#include "net/recovery.h"
#include <assert.h>
#include <stdio.h>
int main(void)
{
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
