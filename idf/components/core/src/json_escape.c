#include "core/util.h"

void util_json_escape(sbuf_t *out, const char *src)
{
    if (!src) {
        return;
    }
    for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
        switch (*p) {
        case '"':  sbuf_append(out, "\\\""); break;
        case '\\': sbuf_append(out, "\\\\"); break;
        case '\n': sbuf_append(out, "\\n"); break;
        case '\r': sbuf_append(out, "\\r"); break;
        case '\t': sbuf_append(out, "\\t"); break;
        default:
            if (*p < 0x20) {
                sbuf_printf(out, "\\u%04x", *p);
            } else {
                sbuf_append_char(out, (char)*p);
            }
        }
    }
}
