#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* lwIP's dual-stack listener returns an IPv4-mapped IPv6 local address. */
static inline bool dc_ap_match(const uint8_t *bytes, size_t len, const uint8_t ap[4])
{
    static const uint8_t mapped[12]={0,0,0,0,0,0,0,0,0,0,0xff,0xff};
    if (!bytes || !ap || !(ap[0]|ap[1]|ap[2]|ap[3])) return false;
    if (len==4) return !memcmp(bytes,ap,4);
    return len==16 && !memcmp(bytes,mapped,sizeof(mapped)) && !memcmp(bytes+12,ap,4);
}

/* Never expose the general dashboard, inbox or write APIs on the recovery AP.
 * During OWE, suspend LAN HTTP too: packets targeting the STA address must not
 * provide another path to the dashboard through the AP+STA interface. */
static inline bool dc_route_allowed(bool ap, bool help, bool get, bool post, const char *uri)
{
    if (!ap) return !help;
    if (post) return !strcmp(uri,"/network/replace");
    return get && (!strcmp(uri,"/") || !strcmp(uri,"/network") ||
                   !strcmp(uri,"/network/info") || !strcmp(uri,"/network/scan") ||
                   !strcmp(uri,"/networks.js") || !strcmp(uri,"/favicon.ico"));
}

/* Only a single, uncompressed IN question. No forwarding, no persistent state. */
static inline size_t dc_portal_answer(uint8_t *packet, size_t len, size_t cap, const uint8_t ap[4])
{
    if (len<17 || len>cap || (packet[2]&0xf8) || packet[4] || packet[5]!=1 ||
        packet[6] || packet[7] || packet[8] || packet[9]) return 0;
    size_t at=12;
    while (at<len && packet[at]) {
        uint8_t n=packet[at++];
        if (n>63 || at+n>=len || at+n>266) return 0;
        at+=n;
    }
    if (at==12 || at+5>len || packet[at+3]!=0 || packet[at+4]!=1) return 0;
    bool ipv4=packet[at+1]==0 && packet[at+2]==1;
    at+=5;
    packet[2]=0x84 | (packet[2]&1);
    packet[3]=0;
    packet[7]=ipv4?1:0;
    packet[10]=packet[11]=0;
    if (!ipv4) return at;
    const uint8_t answer[]={0xc0,0x0c,0,1,0,1,0,0,0,0,0,4};
    if (at+sizeof(answer)+4>cap) return 0;
    memcpy(packet+at,answer,sizeof(answer));
    memcpy(packet+at+sizeof(answer),ap,4);
    return at+sizeof(answer)+4;
}
