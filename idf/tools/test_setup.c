#include "setup_form.h"
#include <stdio.h>
#include <assert.h>

#define BASE "ssid=Demo%2BWiFi&pass=local-demo-wifi&admin=My%23demo%2B123&confirm=My%23demo%2B123"
#define HOOK "&hook=https%3A%2F%2Fopen.feishu.cn%2Fopen-apis%2Fbot%2Fv2%2Fhook%2F00000000-1111-2222-3333-444444444444"
int main(void)
{
    setup_form_t f;
    assert(!setup_parse("ssid=Guest&pass=&auth=open&admin=Testing_123&confirm=Testing_123",&f));
    assert(setup_parse("ssid=Guest&pass=&auth=wpa3&admin=Testing_123&confirm=Testing_123",&f));
    assert(setup_parse(BASE "&auth=open",&f));
    assert(setup_parse(BASE "&auth=enterprise",&f));
    assert(!setup_parse(BASE "&auth=wpa3",&f));
    assert(!setup_parse(BASE,&f) && !f.mask && !f.hook[0]);
    assert(strcmp(f.ssid,"Demo+WiFi")==0);
    assert(!setup_parse(BASE HOOK "&style=text&mask=3",&f));
    assert(f.mask==3 && !strcmp(f.style,"text"));
    assert(!setup_parse(BASE HOOK "&style=card&mask=10&sign=a%26b",&f));
    assert(f.mask==10 && !strcmp(f.style,"card") && !strcmp(f.sign,"a&b"));
    assert(setup_parse(BASE HOOK "&style=card&mask=16",&f));
    assert(setup_parse(BASE HOOK "&style=card&mask=0",&f));
    assert(setup_parse(BASE HOOK "&style=other&mask=1",&f));
    assert(setup_parse(BASE HOOK "%3Ffoo&style=text&mask=3",&f));
    assert(setup_parse(BASE "&hook=https://example.org/&style=text&mask=1",&f));
    assert(setup_parse(BASE "&ssid=duplicate",&f));
    assert(setup_parse(BASE "&sign=%00",&f));
    assert(setup_parse(BASE "&sign=%x",&f));
    assert(setup_parse("ssid=Office&admin=tiny&confirm=tiny",&f));
    assert(setup_parse("ssid=Office&admin=Demo-demo-01&confirm=Demo-demo-02",&f));
    assert(setup_parse("ssid=123456789012345678901234567890123&admin=Demo-demo-01&confirm=Demo-demo-01",&f));
    assert(setup_parse("ssid=Office&pass=short&admin=Demo-demo-01&confirm=Demo-demo-01",&f));
    puts("PASS first-run validation, Wi-Fi, credentials, Feishu URL, masks, optional signing and format");
}
