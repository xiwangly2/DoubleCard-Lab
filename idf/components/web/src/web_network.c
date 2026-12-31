#include "web_internal.h"
#include "core/util.h"
#include "net/recovery.h"
#include "net/captive.h"
#include "net/scan.h"
#include "net/wifi.h"
#include "ota/ota.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

extern const char _binary_network_html_start[];

static esp_err_t result(httpd_req_t *r, const char *issue, bool on_ap)
{
    char payload[320], key[17] = {0};
    uint8_t mac[6] = {0};
    if (!issue && !on_ap && !wifi_recovery_help() && !wifi_recovery_key(key)) issue="换网密码不可用，请检查存储";
    esp_wifi_get_mac(WIFI_IF_STA,mac);
    snprintf(payload,sizeof(payload),"{\"success\":%s,\"error\":\"%s\",\"on_ap\":%s,"
             "\"help\":%s,\"active\":%s,\"changed\":%s,\"ssid\":\"DoubleCard-%02X%02X\",\"key\":\"%s\",\"ip\":\"%s\"}",
             issue?"false":"true",issue?issue:"",on_ap?"true":"false",
             wifi_recovery_help()?"true":"false",wifi_recovery_active()?"true":"false",wifi_switched()?"true":"false",mac[4],mac[5],key,
             wifi_connected() && (!on_ap || wifi_switched())?wifi_ip():"");
    httpd_resp_set_hdr(r,"Cache-Control","no-store");
    httpd_resp_set_type(r,"application/json; charset=utf-8");
    return httpd_resp_sendstr(r,payload);
}

static esp_err_t saved_networks(httpd_req_t *req)
{
    wifi_saved_t list={0};
    const char *problem=NULL;
    if(req->method==HTTP_POST){
        if(!req->content_len || req->content_len>512)
            return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"Bad length");
        char *body=web_read_body(req);
        if(!body)return httpd_resp_send_err(req,HTTPD_400_BAD_REQUEST,"Incomplete");
        char action[16]={0},ssid[36]={0},pass[68]={0},auth[12]={0};
        bool valid=strlen(body)==req->content_len && !strstr(body,"%00") &&
            web_form_get(body,"action",action,sizeof(action)) &&
            web_form_get(body,"ssid",ssid,sizeof(ssid)) && util_is_valid_utf8(ssid);
        web_form_get(body,"pass",pass,sizeof(pass));
        web_form_get(body,"auth",auth,sizeof(auth));
        if(!strcmp(action,"save") && strcmp(auth,"manual") && strcmp(auth,"wpa2") &&
            strcmp(auth,"mixed") && strcmp(auth,"wpa3"))valid=false;
        problem=valid?wifi_saved_edit(action,ssid,pass,!strcmp(auth,"wpa3")):"请检查名称和加密方式";
        explicit_bzero(pass,sizeof(pass));
        explicit_bzero(body,req->content_len);
        free(body);
    }
    if(!problem && !wifi_saved_list(&list))problem="正在切换，请稍后刷新";
    sbuf_t out;
    sbuf_init(&out);
    if(problem)web_json_fail(&out,"%s",problem);
    else{
        sbuf_printf(&out,"{\"success\":true,\"fixed\":%s,\"networks\":[",list.fixed?"true":"false");
        for(int i=0;i<list.count;i++){
            sbuf_printf(&out,"%s{\"ssid\":\"",i?",":"");
            util_json_escape(&out,list.rows[i].ssid);
            sbuf_printf(&out,"\",\"current\":%s,\"auth\":\"%s\"}",list.current==i?"true":"false",
                list.rows[i].wpa3?"wpa3":list.rows[i].protected_net?"personal":"open");
        }
        sbuf_append(&out,"]}");
    }
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    httpd_resp_set_type(req,"application/json; charset=utf-8");
    esp_err_t answer=httpd_resp_sendstr(req,out.oom?"{\"success\":false}":sbuf_cstr(&out));
    sbuf_free(&out);
    return answer;
}

esp_err_t handler_network(httpd_req_t *req)
{
    bool ap=wifi_recovery_on_ap(httpd_req_to_sockfd(req));
    if (!ap && wifi_recovery_help()) return httpd_resp_send_err(req,HTTPD_403_FORBIDDEN,"Recovery AP only");
    if (ap && !dc_portal_canonical(req)) return dc_portal_redirect(req);
    if (!web_require_auth(req)) return ESP_OK;
    if (req->method==HTTP_GET) {
        if (!strcmp(req->uri,"/networks.js")) return dc_scan_script(req);
        if (!ap && !strcmp(req->uri,"/network/profiles"))return saved_networks(req);
        if (!strcmp(req->uri,"/network/scan")) return dc_scan_response(req);
        if (!strcmp(req->uri,"/network/info")) return result(req,NULL,ap);
        httpd_resp_set_type(req,"text/html; charset=utf-8");
        httpd_resp_set_hdr(req,"Cache-Control","no-store");
        httpd_resp_set_hdr(req,"X-Frame-Options","DENY");
        return httpd_resp_sendstr(req,_binary_network_html_start);
    }
    char marker[8];
    if (httpd_req_get_hdr_value_str(req,"X-DoubleCard-Request",marker,sizeof(marker))!=ESP_OK ||
        strcmp(marker,"1")) return httpd_resp_send_err(req,HTTPD_403_FORBIDDEN,"Missing request marker");
    if (ota_busy()) return result(req,"正在升级，请稍后再试",ap);
    if (!ap && !strcmp(req->uri,"/network/profiles"))return saved_networks(req);
    if (!strcmp(req->uri,"/network/start")) {
        if (ap) return httpd_resp_send_err(req,HTTPD_403_FORBIDDEN,"LAN only");
        return result(req,wifi_recovery_open()?NULL:"暂时无法开启热点",ap);
    }
    if (!ap) return httpd_resp_send_err(req,HTTPD_403_FORBIDDEN,"Join the recovery hotspot first");
    if (!req->content_len || req->content_len>512) return result(req,"表单长度错误",ap);
    char *body=web_read_body(req);
    if (!body) return result(req,"请求未完成",ap);
    char ssid[36]={0}, pass[68]={0}, ip[16]={0};
    char auth[12]={0};
    web_form_get(body,"auth",auth,sizeof(auth));
    bool valid = web_form_get(body,"ssid",ssid,sizeof(ssid)) &&
                 web_form_get(body,"pass",pass,sizeof(pass)) && *ssid && strlen(ssid)<=32 &&
                 (pass[0]==0 || (strlen(pass)>=8 && strlen(pass)<=63) ||
                   (strlen(pass)==64 && strspn(pass,"0123456789abcdefABCDEF")==64));
    valid = valid && ((!*pass && !strcmp(auth,"open")) || (*pass &&
        (!strcmp(auth,"manual") || !strcmp(auth,"wpa2") || !strcmp(auth,"wpa3") || !strcmp(auth,"mixed"))));
    explicit_bzero(body,req->content_len);
    free(body);
    bool ok = valid && wifi_change_network(ssid,pass,auth,ip);
    explicit_bzero(pass,sizeof(pass));
    return result(req, ok ? NULL : valid ? "未连接或保存失败，原配置已保留。请检查密码及 4 个网络上限。" :
                  "请检查 Wi-Fi 名称与密码长度。",ap);
}
