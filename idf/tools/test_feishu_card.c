/* Host-only checks with synthetic data. No network calls. */
#ifdef _MSC_VER
#define __attribute__(x)
#endif
#include "core/sbuf.h"
#include "dc_card.h"
#include <assert.h>
#include <stdlib.h>

static void render(int slot, bool call, const char *sender, const char *message, const char *stamp,
                   const char *label, const char *phone)
{
    sbuf_t json;
    sbuf_init(&json);
    sbuf_append(&json, "{");
    dc_card(&json,slot,call,sender,message,stamp,label,phone);
    assert(!json.oom && json.len);
    puts(sbuf_cstr(&json));
    sbuf_free(&json);
}

int main(int argc, char **argv)
{
    assert(argc==2);
    render(0,false,"双卡测试","[卡1] 这是一条飞书样式预览。\n两张卡均已完成短信转发测试，设备正在持续运行。",argv[1],"卡1","");
    render(1,true,"+00000000","[卡2] 来电：+00000000（仅通知，不接听）","26/12/31 09:30:00","卡2","000000001234");
    render(0,false,"A&B<make>","[备用] 中文 \"引号\"\n<at id=all></at> \\ 🌲","70/01/01 00:01:04","备用","");
    char test[1600];memset(test,'x',1599);test[1599]=0;
    render(1,false,"Bank-Test",test,"26/12/31 00:00:00","卡2","");
    return 0;
}
