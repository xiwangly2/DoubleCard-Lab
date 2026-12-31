#include "net/profiles.h"
#include "modem/sim_watch.h"
#include <assert.h>
#include <stdio.h>

static void wifi_tests(void){
    dc_profiles_t p={0};
    saved_pair_t a={"home","dummy-A1",0}, b={"phone","dummy-B2",1},
                 c={"hotel","dummy-C3",0},d={"open","",0},e={"extra","dummy-E4",1};
    assert(!dc_profiles_valid(&p));
    assert(dc_put(&p,&a,true) && dc_put(&p,&b,false));
    assert(dc_find(&p,"home")==0 && dc_find(&p,"phone")==1 && dc_profiles_valid(&p));
    dc_roam_t r={.candidate=-1};
    assert(!dc_due(&r,true,0,0) && !dc_due(&r,true,0,500000)); // no scan on home
    assert(!dc_due(&r,false,0,500001) && !dc_due(&r,false,0,512000));
    assert(dc_due(&r,false,0,512001));
    assert(dc_next(&r,&p,0,false,0,512001)==1);
    assert(!dc_due(&r,true,1,513000));
    assert(dc_due(&r,true,1,543000) && dc_next(&r,&p,1,true,1,543000)==-1);
    assert(!dc_due(&r,true,1,544000));
    assert(dc_next(&r,&p,1,true,0,573000)==-1); // weak signal clears streak
    assert(dc_next(&r,&p,1,true,1,603000)==-1);
    assert(dc_next(&r,&p,1,true,1,633000)==0);
    assert(dc_find(&p,"home")==0 && dc_find(&p,"phone")==1);
    assert(dc_put(&p,&c,false) && dc_put(&p,&d,false));
    assert(!dc_put(&p,&e,false) && !dc_put(&p,&e,true));
    dc_failed(&r,1,700000);
    assert(dc_next(&r,&p,0,false,0,703000)==2);
    dc_failed(&r,2,704000);
    assert(dc_next(&r,&p,0,false,0,706000)==-1);
    assert(dc_next(&r,&p,0,false,0,900000)==1);
    assert(dc_put(&p,&c,true) && p.count==4 && dc_find(&p,"hotel")==0);
    dc_remove(&p,0);
    assert(dc_find(&p,"home")==0 && p.count==3 && !p.entries[3].pass[0]);
    assert(dc_profiles_valid(&p));
    p.entries[2]=a;
    assert(!dc_profiles_valid(&p));
    r=(dc_roam_t){.checked=UINT32_MAX-8000u,.candidate=-1};
    assert(!dc_due(&r,false,1,2000) && dc_due(&r,false,1,6000));
    puts("PASS home, mobile fallback, 2 strong samples for return, cooldown, profile validation and priority");
}

static void sim_tests(void){
    assert(dc_card_parse(NULL)==CARD_UNKNOWN);
    assert(dc_card_parse("\r\n+CPIN: READY\r\nOK\n")==CARD_READY);
    assert(dc_card_parse("+CPIN: NOT READY\nOK")==CARD_BUSY);
    assert(dc_card_parse("+CPIN: NOT INSERTED")==CARD_MISSING);
    assert(dc_card_parse("+CME ERROR: SIM not inserted")==CARD_MISSING);
    assert(dc_card_parse("+CME ERROR: 10\n")==CARD_MISSING);
    assert(dc_card_parse("+CME ERROR: 100\n")==CARD_UNKNOWN);
    assert(dc_card_parse("+CME ERROR: 30\n")==CARD_UNKNOWN);
    assert(dc_card_parse("+CME ERROR: 13\n")==CARD_ERROR);
    assert(dc_card_parse("+CPIN: SIM PUK\n")==CARD_LOCKED);
    assert(dc_card_parse("+CPIN: READY\n+CME ERROR: 10")==CARD_UNKNOWN);
    assert(dc_card_parse("unrelated: +CPIN: NOT INSERTED\n")==CARD_UNKNOWN);
    dc_sim_watch_t a={0},b={0};
    assert(!dc_observe(&a,CARD_READY,true,1,false));
    assert(!dc_observe(&b,CARD_READY,true,5,false));
    assert(!dc_observe(&a,CARD_MISSING,false,0,false));
    assert(!dc_observe(&a,CARD_UNKNOWN,false,-1,false));
    assert(!dc_observe(&a,CARD_MISSING,false,0,false));
    assert(!dc_observe(&a,CARD_MISSING,false,0,true));
    assert(!dc_observe(&a,CARD_MISSING,false,0,false));
    assert(dc_observe(&a,CARD_MISSING,false,0,false)==SIM_LOST);
    assert(!dc_observe(&a,CARD_MISSING,false,0,false));
    assert(!dc_observe(&b,CARD_READY,false,2,false));
    assert(dc_observe(&b,CARD_READY,false,3,false)==SIM_UNREGISTERED);
    assert(!dc_observe(&b,CARD_READY,true,5,false));
    assert(dc_observe(&b,CARD_READY,true,5,false)==SIM_BACK);
    assert(!dc_observe(&a,CARD_BUSY,false,0,false));
    assert(!dc_observe(&a,CARD_READY,true,1,false));
    assert(dc_observe(&a,CARD_READY,true,1,false)==SIM_SEEN);
    assert(!dc_observe(&a,CARD_LOCKED,false,0,false));
    assert(dc_observe(&a,CARD_LOCKED,false,0,false)==SIM_PIN_REQUIRED);
    assert(!dc_observe(&a,CARD_ERROR,false,0,false));
    assert(dc_observe(&a,CARD_ERROR,false,0,false)==SIM_IO_ERROR);
    puts("PASS separate slot events, absent vs radio loss, exact CPIN, CME 10/100, lock, transition and restoration");
}

int main(void){wifi_tests();sim_tests();return 0;}
