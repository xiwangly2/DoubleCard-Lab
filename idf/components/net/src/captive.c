#include "net/captive.h"
#include "net/portal_check.h"
#include "core/log.h"
#include "esp_netif_net_stack.h"
#include "lwip/netif.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"
#include "lwip/udp.h"

bool dc_ap_socket(int fd)
{
    esp_netif_t *ap=esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    esp_netif_ip_info_t info;
    struct sockaddr_storage local={0};
    socklen_t n=sizeof(local);
    if (!ap || !esp_netif_is_netif_up(ap) || esp_netif_get_ip_info(ap,&info)!=ESP_OK ||
        getsockname(fd,(struct sockaddr *)&local,&n)) return false;
    const uint8_t *ip=(const uint8_t *)&info.ip.addr;
    if (local.ss_family==AF_INET && n>=sizeof(struct sockaddr_in))
        return dc_ap_match((const uint8_t *)&((struct sockaddr_in *)&local)->sin_addr,4,ip);
#if CONFIG_LWIP_IPV6
    if (local.ss_family==AF_INET6 && n>=sizeof(struct sockaddr_in6))
        return dc_ap_match((const uint8_t *)&((struct sockaddr_in6 *)&local)->sin6_addr,16,ip);
#endif
    return false;
}

bool dc_portal_canonical(httpd_req_t *req)
{
    char host[32]={0};
    return httpd_req_get_hdr_value_str(req,"Host",host,sizeof(host))==ESP_OK &&
           (!strcmp(host,"192.168.4.1") || !strcmp(host,"192.168.4.1:80"));
}

esp_err_t dc_portal_redirect(httpd_req_t *req)
{
    httpd_resp_set_status(req,"302 Found");
    httpd_resp_set_hdr(req,"Location","http://192.168.4.1/");
    httpd_resp_set_hdr(req,"Cache-Control","no-store");
    httpd_resp_set_type(req,"text/html; charset=utf-8");
    return httpd_resp_sendstr(req,"<a href=\"http://192.168.4.1/\">DoubleCard Lab · 打开配网</a>");
}

/* Only the TCP/IP thread accesses this PCB. Bind both the SoftAP IP and netif. */
static struct udp_pcb *listener;
static void answer(void *arg,struct udp_pcb *pcb,struct pbuf *p,const ip_addr_t *src,u16_t port)
{
    struct netif *net=arg;
    uint8_t packet[528];
    if (!p) return;
    if (netif_is_up(net) && IP_IS_V4(src) &&
        ip4_addr_netcmp(ip_2_ip4(src),netif_ip4_addr(net),netif_ip4_netmask(net)) &&
        p->tot_len<=512 && pbuf_copy_partial(p,packet,p->tot_len,0)==p->tot_len) {
        size_t size=dc_portal_answer(packet,p->tot_len,sizeof(packet),
                                     (const uint8_t *)&netif_ip4_addr(net)->addr);
        if (size) {
            struct pbuf *reply=pbuf_alloc(PBUF_TRANSPORT,(u16_t)size,PBUF_RAM);
            if (reply) {
                if (pbuf_take(reply,packet,(u16_t)size)==ERR_OK) udp_sendto_if(pcb,reply,src,port,net);
                pbuf_free(reply);
            }
        }
    }
    pbuf_free(p);
}

static void configure_dns(void *arg)
{
    struct netif *net=arg;
    if (listener) { udp_remove(listener);listener=NULL; }
    if (!net) return;
    listener=udp_new_ip_type(IPADDR_TYPE_V4);
    if (!listener) return;
    ip_addr_t addr;
    ip_addr_copy_from_ip4(addr,*netif_ip4_addr(net));
    udp_bind_netif(listener,net);
    if (udp_bind(listener,&addr,53)!=ERR_OK) {udp_remove(listener);listener=NULL;return;}
    udp_recv(listener,answer,net);
}

void dc_captive_start(esp_netif_t *ap)
{
    esp_netif_ip_info_t ip;
    if (!ap || esp_netif_get_ip_info(ap,&ip)!=ESP_OK || !ip.ip.addr) return;
    esp_netif_dns_info_t dns={0};
    dns.ip.type=ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4=ip.ip;
    uint8_t offer_dns=2;
    esp_netif_dhcps_stop(ap);
    esp_err_t opt=esp_netif_dhcps_option(ap,ESP_NETIF_OP_SET,ESP_NETIF_DOMAIN_NAME_SERVER,
                                        &offer_dns,sizeof(offer_dns));
    esp_err_t set=esp_netif_set_dns_info(ap,ESP_NETIF_DNS_MAIN,&dns);
    esp_err_t start=esp_netif_dhcps_start(ap);
    err_t cb=tcpip_callback(configure_dns,esp_netif_get_netif_impl(ap));
    if (opt!=ESP_OK || set!=ESP_OK || start!=ESP_OK || cb!=ERR_OK)
        log_line("热点自动引导不可用，请手动访问 http://192.168.4.1/");
}

void dc_captive_stop(void)
{
    tcpip_callback(configure_dns,NULL);
}
