#ifdef _MSC_VER
#define __attribute__(x)
#endif
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
int util_hex_val(char c) {
    if(c>='0' && c<='9') return c-'0';
    if(c>='a' && c<='f') return c-'a'+10;
    if(c>='A' && c<='F') return c-'A'+10;
    return -1;
}
#include "../components/modem/src/pdu.c"

#include "mock_inbox.h"
typedef int esp_timer_handle_t;
static int64_t ticks;
static int64_t esp_timer_get_time(void){return ticks*1000;}
typedef struct {void (*callback)(void *); const char *name;} esp_timer_create_args_t;
#undef xSemaphoreTake
#define xSemaphoreTake(a,b) 1
#define pdTRUE 1
#define esp_timer_create(a,b) ((void)0)
#define esp_timer_start_periodic(a,b) ((void)0)

#include "../components/modem/src/sms_assembler.c"
static char got[2][8000];
static int emitted[2];
static char headers[2][16][64];
static void capture(int slot,const char *sender,const char *text,size_t bytes,const char *t,const char *prefix){
    assert(strlen(prefix)+bytes<SMS_RECORD_CAP);
    assert((text[0]&0xc0)!=0x80);
    assert(!text[bytes] || (text[bytes]&0xc0)!=0x80);
    assert(strlen(got[slot])+bytes < sizeof(got[slot]));
    assert(emitted[slot]<16);
    strcpy(headers[slot][emitted[slot]++],prefix);
    strncat(got[slot],text,bytes);
}
static void test_merge(void){
    sms_assembler_init(capture);
    sms_deliver_t m={0};
    strcpy(m.sender,"source");m.concat_total=12;m.concat_ref=7;
    for(int n=12;n>=1;--n) {
        m.concat_part=n;
        for(int slot=0;slot<2;++slot){
            m.text[0]=0;
            for(int k=0;k<67;++k)strcat(m.text,slot?"乙":"甲");
            sms_assembler_feed(slot,&m);
            if(n==3)sms_assembler_feed(slot,&m);
        }
    }
    for(int j=0;j<2;++j){
        assert(emitted[j]==2 && strlen(got[j])==2412);
        assert(strstr(headers[j][0],"1/2") && strstr(headers[j][1],"2/2"));
        for(int i=0;i<804;++i)assert(!memcmp(got[j]+3*i,j?"乙":"甲",3));
    }
    puts("PASS dual 12-part reverse order + duplicate: 2412 UTF-8 bytes per SIM");
    m.concat_total=3;m.concat_part=2;strcpy(m.text,"only-two");
    sms_assembler_feed(1,&m);
    ticks=31000;assembler_tick(NULL);
    assert(strstr(got[1],"[缺失分段1]only-two[缺失分段3]"));
    puts("PASS missing markers after 30s timeout");
    memset(got,0,sizeof(got));memset(emitted,0,sizeof(emitted));
    m.concat_total=25; m.concat_ref=65;
    for(int i=1;i<=25;i++){
        m.concat_part=i;snprintf(m.text,sizeof(m.text),"<%02d>",i);
        sms_assembler_feed(0,&m);
    }
    assert(emitted[0]==3 && strlen(got[0])==100);
    assert(strstr(headers[0][0],"1-12/25")&&strstr(headers[0][1],"13-24/25")&&strstr(headers[0][2],"25-25/25"));
    for(int i=1;i<=25;++i){
        char tmp[8];snprintf(tmp,sizeof(tmp),"<%02d>",i);
        assert(!memcmp(got[0]+4*(i-1),tmp,4));
    }
    char mixed[3100];memset(mixed,'X',1535);mixed[1535]=0;
    for(int i=0;i<310;++i)strcat(mixed,"\xf0\x9f\x98\x80");
    memset(got,0,sizeof(got));memset(emitted,0,sizeof(emitted));
    group_emit(0,"test",mixed,"stamp",4,0,12);
    assert(emitted[0]==2 && !strcmp(got[0],mixed));
    mixed[1599]=0;
    group_emit(1,"test",mixed,"stamp",4,0,12);
    assert(emitted[1]==1 && !strcmp(got[1],mixed) && !headers[1][0][0]);
    puts("PASS 25 network parts, multi-byte split, 1599-byte boundary");
}


static void persist(int sim,const char *sender,const char *text,size_t len,const char *stamp,const char *prefix)
{
    char record[SMS_RECORD_CAP]={0};
    assert(len+strlen(prefix)<sizeof(record));
    strcpy(record,prefix);strncat(record,text,len);
    assert(box_store(sim,false,sender,stamp,record));
}

/* 9 real SMS-DELIVER PDUs, 8x67 + 4 UCS2 code units. No modem or network. */
static void test_long_pipeline(void)
{
    config.channels=routes;config.channel_count=2;
    routes[0].enabled=true;routes[1].enabled=true;
    strcpy(routes[0].url,"local-a");strcpy(routes[1].url,"local-b");
    boot(true);
    assert(box_set_rule(0,1)&&box_set_rule(1,2));
    sms_assembler_init(persist);
    uint8_t all[1080];
    char expected[1700]={0};
    for(int i=0;i<540;i++){
        uint32_t code=(uint32_t)(0x4e00+i);
        all[2*i]=(uint8_t)(code>>8);all[2*i+1]=(uint8_t)code;
    }
    assert(ucs2_to_utf8(all,sizeof(all),expected,sizeof(expected))==1620);
    for(int part=9;part>0;--part){
        int offset=(part-1)*134;
        int size=part==9?8:134;
        char hex[512];
        int n=snprintf(hex,sizeof(hex),"004004812143000862211321000000%02X0500034D09%02X",6+size,part);
        for(int i=0;i<size;i++)n+=snprintf(hex+n,sizeof(hex)-n,"%02X",all[offset+i]);
        sms_deliver_t sms={0};
        assert(pdu_decode_deliver(hex,&sms));
        sms_assembler_feed(0,&sms);
    }
    boot(false);
    box_stats_t stats;box_stats(&stats);
    assert(stats.count==2&&stats.pending==2);
    char joined[1700]={0};
    box_record_t r;
    for(int i=1;i<=2;i++){
        assert(box_read(i,0,0,&r)&&r.msg.plan==1);
        char header[64];snprintf(header,sizeof(header),"[长短信#77 %d/2] ",i);
        assert(!strncmp(header,r.msg.text,strlen(header)));
        strcat(joined,r.msg.text+strlen(header));
    }
    assert(!strcmp(joined,expected));
    unsigned d;
    assert(box_claim(&r,&d,1)&&r.msg.id==1&&d==0);box_finish(1,d,BOX_AGAIN,1);
    assert(box_claim(&r,&d,2)&&r.msg.id==2&&d==0);box_finish(2,d,BOX_OK,2);
    boot(false);
    assert(box_claim(&r,&d,4)&&r.msg.id==1&&d==0);box_finish(1,d,BOX_OK,4);
    boot(false);assert(!box_claim(&r,&d,100));
    puts("PASS 9 PDUs -> 540 Chinese characters -> 2 numbered records -> reboot -> exact text -> retry failed fragment only");
}

int main(void) {
    test_long_pipeline();
    test_merge();
    char out[1024]={0}, body[1024]={0};
    const char *num="00000000000";
    for(int i=0;i<70;i++) strcat(body,"中");
    assert(pdu_encode_submit(num,body,out,sizeof(out))>0);
    strcat(body,"中");
    assert(pdu_encode_submit(num,body,out,sizeof(out))<0);
    memset(body,'a',160);body[160]=0;
    assert(pdu_encode_submit(num,body,out,sizeof(out))>0);
    body[160]='a';body[161]=0;
    assert(pdu_encode_submit(num,body,out,sizeof(out))<0);
    puts("PASS GSM7 160/161 and Chinese 70/71");
    sms_deliver_t m;
    assert(!pdu_decode_deliver("004004812143000462211321000000090605040B8423F00102",&m));
    assert(pdu_decode_deliver("000004812143000862211321000000024E2D",&m));
    assert(strcmp(m.text,"中")==0);
    puts("PASS binary 8-bit SMS rejected, next SMS decoded");
    assert(pdu_decode_deliver("00400481214300086221132100000008050003080C0C4E2D",&m));
    assert(m.concat_ref==8 && m.concat_part==12 && m.concat_total==12);
    puts("PASS received concatenated UDH with 12 parts");
    return 0;
}
