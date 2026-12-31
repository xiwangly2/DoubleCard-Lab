#pragma once
/* 只依赖标准库，供设备与主机测试共用。绝不把表单写进日志。 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

typedef struct {
    char ssid[33], pass[65], admin[32], confirm[32], hook[160], sign[80], style[8], auth[12];
    unsigned mask;
} setup_form_t;

static inline int setup_hex(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static inline bool setup_field(const char *body, const char *key, char *out, size_t cap)
{
    const size_t n = strlen(key);
    bool found = false;
    *out = 0;
    for (const char *p = body; p && *p;) {
        if (!strncmp(p,key,n) && p[n]=='=') {
            if (found) return false;
            found = true;
            const char *s = p + n + 1;
            size_t len = 0;
            while (*s && *s!='&') {
                if (len + 1 >= cap) return false;
                unsigned char c = *s++;
                if (c == '+') c = ' ';
                else if (c == '%') {
                    if (!s[0] || !s[1] || setup_hex(s[0])<0 || setup_hex(s[1])<0) return false;
                    c = (unsigned char)(setup_hex(s[0])*16 + setup_hex(s[1]));
                    s += 2;
                }
                if (!c || c < 32 || c == 127) return false;
                out[len++] = (char)c;
            }
            out[len] = 0;
        }
        p = strchr(p,'&');
        if (p) ++p;
    }
    return true;
}

static inline bool setup_hook_valid(const char *url)
{
    const char prefix[]="https://open.feishu.cn/open-apis/bot/v2/hook/";
    if (strncmp(url,prefix,sizeof(prefix)-1)) return false;
    const char *p = url + sizeof(prefix) - 1;
    if (strlen(p)!=36) return false;
    for (size_t i=0;i<36;i++) {
        if (i==8 || i==13 || i==18 || i==23) {if (p[i]!='-') return false;}
        else if (setup_hex(p[i])<0) return false;
    }
    return true;
}

static inline const char *setup_parse(const char *body, setup_form_t *f)
{
    memset(f, 0, sizeof(*f));
    char mask[3];
#define DC_FIELD(key) setup_field(body,#key,f->key,sizeof(f->key))
    if (!DC_FIELD(ssid) || !DC_FIELD(pass) || !DC_FIELD(admin) ||
        !DC_FIELD(confirm) || !DC_FIELD(hook) || !DC_FIELD(sign) ||
        !DC_FIELD(style) || !DC_FIELD(auth) || !setup_field(body,"mask",mask,sizeof(mask)))
        return "输入超长或编码有误";
#undef DC_FIELD
    if (!*f->ssid) return "请选择或填写 2.4 GHz 网络";
    if ((!strcmp(f->auth,"open") && *f->pass) ||
        (strcmp(f->auth,"open") && !*f->pass)) return "请填写网络密码，或明确选择开放网络";
    if (*f->auth && strcmp(f->auth,"open") && strcmp(f->auth,"wpa2") &&
        strcmp(f->auth,"mixed") && strcmp(f->auth,"wpa3") && strcmp(f->auth,"manual"))
        return "暂不支持此加密方式";
    if (*f->pass && (strlen(f->pass)<8 || (strlen(f->pass)==64 &&
        strspn(f->pass,"0123456789abcdefABCDEF")!=64))) return "请检查 Wi-Fi 密码长度";
    if (strlen(f->admin)<10 || strspn(f->admin,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&()*+,-./:;<=>?@[]^_{|}~")!=strlen(f->admin))
        return "管理密码需为 10 至 31 位英文字母、数字或常用符号";
    if (strcmp(f->admin,f->confirm)) return "两次管理密码不一致";
    if (!*f->hook) return *f->sign ? "填写签名密钥时还需要 Webhook" : NULL;
    if (!setup_hook_valid(f->hook)) return "请粘贴飞书自定义机器人的完整 HTTPS Webhook 地址";
    if (strcmp(f->style,"text") && strcmp(f->style,"card")) return "请选择文本或卡片";
    if (!*mask || strspn(mask,"0123456789")!=strlen(mask) || (f->mask=(unsigned)atoi(mask))<1 ||
        f->mask>15) return "请选择至少一项转发事件";
    return NULL;
}
