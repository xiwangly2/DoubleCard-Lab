#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#define DC_WIFI_MAX 4
#define DC_RETURN_DBM (-75)
#define DC_RETURN_MS 30000u
#define DC_RETRY_MS 12000u
#define DC_BACKOFF_MS 180000u

typedef struct { char ssid[33], pass[65]; uint8_t wpa3; } saved_pair_t;
typedef struct { uint8_t count; saved_pair_t entries[DC_WIFI_MAX]; } dc_profiles_t;

static inline int dc_find(const dc_profiles_t *p, const char *ssid)
{
    for(int i=0;i<p->count;i++) if(!strcmp(ssid,p->entries[i].ssid))return i;
    return -1;
}

static inline bool dc_profiles_valid(const dc_profiles_t *p)
{
    if (!p->count || p->count>DC_WIFI_MAX) return false;
    for(int i=0;i<p->count;i++){
        const saved_pair_t *v=&p->entries[i];
        if (!v->ssid[0] || v->ssid[32] || v->pass[64] || v->wpa3>1 ||
            (v->wpa3 && !v->pass[0]) || dc_find(p,v->ssid)!=i) return false;
    }
    return true;
}

static inline void dc_remove(dc_profiles_t *p,int i)
{
    if (i<0 || i>=p->count) return;
    memmove(p->entries+i,p->entries+i+1,(p->count-i-1)*sizeof(saved_pair_t));
    memset(&p->entries[--p->count],0,sizeof(saved_pair_t));
}

/* Persist user choices only. A successful roam never changes priority. */
static inline bool dc_put(dc_profiles_t *p,const saved_pair_t *v,bool first)
{
    int i=dc_find(p,v->ssid);
    if (i<0 && p->count>=DC_WIFI_MAX) return false;
    if (first) {
        dc_remove(p,i);
        memmove(p->entries+1,p->entries,p->count*sizeof(saved_pair_t));
        p->count++;
        i=0;
    } else if(i<0) i=p->count++;
    p->entries[i]=*v;
    return true;
}

typedef struct {
    uint32_t checked, failed[DC_WIFI_MAX];
    uint8_t cooldown;
    int8_t candidate;
    bool online;
} dc_roam_t;

static inline void dc_failed(dc_roam_t *s,int i,uint32_t now)
{
    s->cooldown|=1u<<i;
    s->failed[i]=now;
}
static inline bool dc_eligible(dc_roam_t *s,int i,uint32_t now)
{
    if(now-s->failed[i]>=(s->online?DC_BACKOFF_MS:45000u))s->cooldown&=~(1u<<i);
    return !(s->cooldown&(1u<<i));
}

static inline bool dc_due(dc_roam_t *s,bool online,int current,uint32_t now)
{
    if(online!=s->online){
        s->online=online;s->checked=now;s->candidate=-1;
    }
    if (current<0 || (online && current==0) ||
        now-s->checked < (online?DC_RETURN_MS:DC_RETRY_MS)) return false;
    s->checked=now;
    return true;
}

/* Never join an open AP as an unattended fallback. The existing primary
 * may still be an open network explicitly selected by the user. */
static inline int dc_next(dc_roam_t *s,const dc_profiles_t *p,int current,
                          bool online,uint8_t strong,uint32_t now)
{
    int best=-1;
    for(int i=0;i<(online?current:p->count);i++){
        if (i==current || !p->entries[i].pass[0] || !dc_eligible(s,i,now))continue;
        if (online && !(strong&(1u<<i))) continue;
        best=i;break;
    }
    bool confirmed=!online || (best>=0 && best==s->candidate);
    s->candidate=(int8_t)(confirmed?-1:best);
    return confirmed?best:-1;
}
