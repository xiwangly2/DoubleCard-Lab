#pragma once
#include <stdio.h>
#include <string.h>
#include "core/util.h"

/* 所有外部正文都使用 plain_text。仅受限的时间和号码可拼进带粗体的字段，
 * 避免来自短信的富文本或提及被当成飞书标记执行。 */
static inline void dc_field(sbuf_t *out, const char *key, const char *value)
{
    bool trusted = strspn(value, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ +:/.-") == strlen(value);
    sbuf_append(out, "{\"is_short\":true,\"text\":{");
    if (trusted) sbuf_printf(out, "\"tag\":\"lark_md\",\"content\":\"**%s**\\n", key);
    else sbuf_printf(out, "\"tag\":\"plain_text\",\"content\":\"%s\\n", key);
    util_json_escape(out, value);
    sbuf_append(out, "\"}}");
}

/* 调用方已输出 JSON 起始括号及可选签名。直接写入发送缓冲，避免重复复制正文。 */
static inline void dc_card(sbuf_t *out, int slot, bool call, const char *sender,
                           const char *message, const char *stamp, const char *label,
                           const char *phone)
{
    char datetime[32] = {0};
    if (strlen(stamp) == 17 && stamp[2]=='/' && stamp[5]=='/' && stamp[8]==' ' &&
        stamp[11]==':' && stamp[14]==':' && strspn(stamp,"0123456789/: ")==17) {
        snprintf(datetime, sizeof(datetime), "20%s", stamp);
        datetime[4] = datetime[7] = '-';
        if (!strncmp(stamp,"70/01/01",8)) strcpy(datetime,"时间未同步");
    }
    const char *name = *sender ? sender : "未知来源";
    char tag[32];
    snprintf(tag,sizeof(tag),"[%s] ",label);
    if (*label && !strncmp(message,tag,strlen(tag))) message+=strlen(tag);
    sbuf_append(out, "\"msg_type\":\"interactive\",\"card\":{\"config\":{\"wide_screen_mode\":true},"
                "\"header\":{\"template\":\"turquoise\",\"title\":{\"tag\":\"plain_text\",\"content\":\"");
    util_json_escape(out,name);
    sbuf_printf(out," · %s · SIM %d\"}},\"elements\":[{\"tag\":\"div\",\"fields\":[",
                call ? "来电" : "短信",slot+1);
    dc_field(out,"时间",datetime[0] ? datetime : (*stamp ? stamp : "时间未同步"));
    sbuf_append(out,",");
    dc_field(out,"来源",name);
    sbuf_append(out,"]},{\"tag\":\"div\",\"text\":{\"tag\":\"plain_text\",\"content\":\"");
    util_json_escape(out,message);
    sbuf_append(out,"\"}},{\"tag\":\"hr\"},{\"tag\":\"note\",\"elements\":[{\"tag\":\"plain_text\",\"content\":\"");
    sbuf_printf(out,"SIM %d",slot+1);
    char default_name[12];
    snprintf(default_name,sizeof(default_name),"卡%d",slot+1);
    if (*label && strcmp(label,default_name)) {
        sbuf_append(out," · ");
        util_json_escape(out,label);
    }
    size_t n = strlen(phone);
    if (n >= 4 && strspn(phone+n-4,"0123456789")==4)
        sbuf_printf(out," · 尾号 %s",phone+n-4);
    sbuf_append(out," · DoubleCard Lab\"}]}]}}");
}
