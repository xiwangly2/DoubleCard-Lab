#pragma once
#include <stdbool.h>
#include <string.h>

typedef enum { CARD_UNKNOWN, CARD_READY, CARD_MISSING, CARD_LOCKED, CARD_BUSY, CARD_ERROR } dc_card_t;
static inline const char *dc_card_name(dc_card_t card)
{
    switch(card){
    case CARD_READY: return "ready";
    case CARD_MISSING: return "absent";
    case CARD_LOCKED: return "locked";
    case CARD_BUSY: return "pending";
    case CARD_ERROR: return "fault";
    default: return "unknown";
    }
}

/* Only interpret a complete line from a CPIN query. In particular NOT READY
 * is not READY, CME 100 is not 10, and radio failures say nothing about a SIM. */
static inline dc_card_t dc_card_parse(const char *s)
{
    dc_card_t result=CARD_UNKNOWN;
    while(s && *s){
        s+=strspn(s," \t\r\n");
        size_t len=strcspn(s,"\r\n");
        const char *next=s+len;
        while(len && (s[len-1]==' ' || s[len-1]=='\t'))len--;
        bool cme=len>=11 && !memcmp(s,"+CME ERROR:",11);
        if(cme || (len>=6 && !memcmp(s,"+CPIN:",6))){
            size_t skip=cme?11:6;
            while(skip<len && (s[skip]==' ' || s[skip]=='\t'))skip++;
            s+=skip;len-=skip;
#define LINE(v) (len==sizeof(v)-1 && !memcmp(s,v,len))
            dc_card_t card=CARD_UNKNOWN;
            if(!cme && LINE("READY"))card=CARD_READY;
            else if(LINE("NOT INSERTED") || LINE("SIM NOT INSERTED") ||
                    LINE("SIM not inserted") || (cme && LINE("10")))card=CARD_MISSING;
            else if(LINE("SIM PIN") || LINE("SIM PUK") || (cme && (LINE("11") || LINE("12") ||
                    LINE("SIM PIN required") || LINE("SIM PUK required"))))card=CARD_LOCKED;
            else if(LINE("NOT READY") || LINE("SIM busy") || (cme && LINE("14")))card=CARD_BUSY;
            else if(cme && (LINE("13") || LINE("15") || LINE("SIM failure") || LINE("SIM wrong")))card=CARD_ERROR;
#undef LINE
            if(card==CARD_UNKNOWN || (result!=CARD_UNKNOWN && card!=result))return CARD_UNKNOWN;
            result=card;
        }
        s=next;
    }
    return result;
}

typedef enum { SIM_UNSURE, SIM_ONLINE, SIM_MISSING, SIM_LOCKED, SIM_FAULT, SIM_NO_SERVICE } dc_sim_health_t;
typedef enum { SIM_SILENT, SIM_LOST, SIM_SEEN, SIM_PIN_REQUIRED, SIM_IO_ERROR, SIM_UNREGISTERED, SIM_BACK } dc_sim_change_t;
typedef struct {dc_sim_health_t stable,candidate;} dc_sim_watch_t;

static inline dc_sim_change_t dc_observe(dc_sim_watch_t *w,dc_card_t card,bool registered,
                                         int stat,bool paused)
{
    dc_sim_health_t state=SIM_UNSURE;
    if(!paused){
        if(card==CARD_MISSING)state=SIM_MISSING;
        if(card==CARD_LOCKED)state=SIM_LOCKED;
        if(card==CARD_ERROR)state=SIM_FAULT;
        if(card==CARD_READY && registered)state=SIM_ONLINE;
        if(card==CARD_READY && !registered && (stat==0 || stat==2 || stat==3))state=SIM_NO_SERVICE;
    }
    if(state==SIM_UNSURE || state==w->stable){
        w->candidate=SIM_UNSURE;
        return SIM_SILENT;
    }
    if(state!=w->candidate && !(state==SIM_ONLINE && w->stable==SIM_UNSURE)){
        w->candidate=state;
        return SIM_SILENT;
    }
    dc_sim_health_t before=w->stable;
    w->candidate=SIM_UNSURE;
    w->stable=state;
    if(state==SIM_MISSING)return SIM_LOST;
    if(state==SIM_LOCKED)return SIM_PIN_REQUIRED;
    if(state==SIM_FAULT)return SIM_IO_ERROR;
    if(before==SIM_MISSING || before==SIM_LOCKED || before==SIM_FAULT)return SIM_SEEN;
    if(state==SIM_NO_SERVICE)return SIM_UNREGISTERED;
    return before==SIM_NO_SERVICE?SIM_BACK:SIM_SILENT;
}
