#pragma once
/* Build only on host. The test includes the production journal implementation.
 * Hardware mocks enforce one-way bit writes and whole-sector erases. */
#ifdef _MSC_VER
#define __attribute__(x)
#endif
#define BOX_HOST_TEST
#include "core/inbox.h"
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
typedef struct { unsigned address, size; bool encrypted; } esp_partition_t;
typedef int SemaphoreHandle_t;
typedef int esp_err_t;
typedef int nvs_handle_t;
#define ESP_OK 0
#define ESP_ERR_NVS_NOT_FOUND 2
#define ESP_PARTITION_TYPE_DATA 1
#define xSemaphoreCreateMutex() 1
#define xSemaphoreTake(a,b) ((void)0)
#define xSemaphoreGive(a) ((void)0)
#define NVS_READONLY 1
#define NVS_READWRITE 2
static unsigned char flash[57344], masks[BOX_DESTS];
static bool have_rules;
static int cut = -1;
static esp_partition_t testpart = {0x12000, sizeof(flash), false};
static app_config_t config;
static push_channel_t routes[2];

void log_line(const char *fmt, ...) { (void)fmt; }
app_config_t *config_lock(void) {return &config;}
void config_unlock(void) {}
bool config_mail_active(const app_config_t *cfg){return cfg->mail_enabled;}
bool config_push_channel_valid(const push_channel_t *ch){return ch->enabled;}
static int nvs_open(const char *ns, int mode, int *h) { *h=1; return 0; }
static void nvs_close(int h) {}
static int nvs_commit(int h) {return 0;}
static int nvs_get_blob(int h, const char *k, void *p, size_t *n){
    if(!have_rules) return 2;
    memcpy(p,masks,*n);return 0;
}
static int nvs_set_blob(int h, const char *k, const void *p, size_t n){
    have_rules=true;memcpy(masks,p,n);return 0;
}
static const esp_partition_t *esp_partition_find_first(int t, int st, const char *s){return &testpart;}
static int esp_partition_read(const esp_partition_t *p,size_t off,void *data,size_t n){
    assert(off+n<=sizeof(flash));memcpy(data,flash+off,n);return 0;
}
static int esp_partition_write(const esp_partition_t *p,size_t off,const void *data,size_t n){
    assert(off+n<=sizeof(flash));
    for(size_t i=0;i<n;i++){
        if(cut==0) {cut=-1;return -1;}
        if(cut>0) cut--;
        unsigned char b=((const unsigned char*)data)[i];
        assert((flash[off+i]&b)==b); flash[off+i]=b;
    }
    return 0;
}
static int esp_partition_erase_range(const esp_partition_t *p,size_t off,size_t n){
    assert(!(off%4096) && n==4096 && off+n<=sizeof(flash));memset(flash+off,255,n);return 0;
}
static uint32_t esp_rom_crc32_le(uint32_t v,const void *p,size_t n){
    const unsigned char *ptr=p;v=~v;
    while(n--){v^=*ptr++;for(int i=0;i<8;i++)v=(v>>1)^((0u-(v&1))&0xedb88320u);}
    return ~v;
}
#include "../components/core/src/inbox.c"

static void boot(bool fresh){
    if(fresh){memset(flash,255,sizeof(flash));have_rules=false;}
    memset(index_cache,0,sizeof(index_cache));
    serial=lost=damaged=hand=next_delivery=0;part=NULL;
    box_init();
}
