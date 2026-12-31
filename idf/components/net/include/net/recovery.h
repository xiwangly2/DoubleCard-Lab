#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DC_AP_WAIT 600u
#define DC_AP_LIFE 900u
#define DC_AP_GRACE 30u
#define DC_HOLD_MS 5000u
#define DC_HELP_HOLD_MS 10000u
#define DC_HELP_LIFE 180u

typedef struct {
    uint32_t since, held, opened, help_start;
    bool down, latched, active, manual, help;
} dc_recovery_t;
typedef enum { DC_NOOP, DC_OPEN, DC_MANUAL, DC_HELP, DC_CLOSE } dc_transition_t;

/* 仅本地 STA 未取得 IP 才计离线。互联网探测失败不算丢失路由器。 */
static inline dc_transition_t dc_tick(dc_recovery_t *s, uint32_t ms, bool online, bool pressed)
{
    if (online) s->since=ms;
    if (pressed && !s->down) { s->down=true; s->held=ms; }
    // Delay the protected AP until release so a long hold only starts one radio mode.
    bool launch=s->down && !s->latched &&
                (pressed ? ms-s->held>=DC_HELP_HOLD_MS : ms-s->held>=DC_HOLD_MS);
    if (!pressed) s->down=s->latched=false;
    if (launch) {
        s->latched=pressed;
        return ms-s->held>=DC_HELP_HOLD_MS ? DC_HELP : DC_MANUAL;
    }
    if (s->active) {
        if ((s->help && ms-s->help_start>=DC_HELP_LIFE*1000u) ||
            ms-s->opened>=DC_AP_LIFE*1000u ||
            (online && !s->manual && ms-s->opened>=DC_AP_GRACE*1000u)) {
            s->since=ms;
            return DC_CLOSE;
        }
    } else if (!online && !pressed && ms-s->since >= DC_AP_WAIT*1000u) {
        s->since=ms;
        return DC_OPEN;
    }
    return DC_NOOP;
}

static inline void dc_opened(dc_recovery_t *s, uint32_t ms, bool manual, bool help)
{
    s->opened=s->help_start=ms;
    s->active=true;
    s->help=help;
    s->manual=manual;
}

bool wifi_recovery_help(void);
uint32_t wifi_help_session(void);
bool wifi_recovery_key(char out[17]);
void wifi_recovery_start(bool (*updating)(void));
bool wifi_recovery_on_ap(int socket_fd);
bool wifi_recovery_open(void);
bool wifi_recovery_active(void);
bool wifi_recovery_busy(void);
bool wifi_scan_acquire(void);
void wifi_scan_release(void);
bool wifi_switched(void);
bool wifi_change_network(const char *ssid, const char *pass, const char *auth, char ip[16]);
