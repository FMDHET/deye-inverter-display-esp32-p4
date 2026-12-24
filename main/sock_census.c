#include "sock_census.h"
#include "esp_attr.h"

#include <stdio.h>
#include <string.h>
#include <stdbool.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/sockets.h"

static const char *TAG = "sockets";

typedef struct {
    int      fd;
    int      type;              /* SOCK_STREAM / SOCK_DGRAM / SOCK_RAW */
    uint16_t lport;
    bool     has_peer;
    char     peer[24];          /* "a.b.c.d:port"                       */
    uint16_t pport;
} sk_info_t;

static bool probe(int fd, sk_info_t *o)
{
    int type = 0;
    socklen_t tl = sizeof(type);
    if (lwip_getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl) != 0) return false;   /* free */
    memset(o, 0, sizeof(*o));
    o->fd = fd; o->type = type;
    /* The HTTP servers listen on IPv6 (IPv4 clients arrive v4-mapped), so
     * read both families. */
    struct sockaddr_storage a;
    socklen_t al = sizeof(a);
    if (lwip_getsockname(fd, (struct sockaddr *)&a, &al) == 0) {
        if (a.ss_family == AF_INET)       o->lport = ntohs(((struct sockaddr_in *)&a)->sin_port);
#if LWIP_IPV6
        else if (a.ss_family == AF_INET6) o->lport = ntohs(((struct sockaddr_in6 *)&a)->sin6_port);
#endif
    }
    al = sizeof(a);
    if (lwip_getpeername(fd, (struct sockaddr *)&a, &al) == 0) {
        char ip[40] = "";
        if (a.ss_family == AF_INET) {
            struct sockaddr_in *v4 = (struct sockaddr_in *)&a;
            inet_ntoa_r(v4->sin_addr, ip, sizeof(ip));
            o->pport = ntohs(v4->sin_port);
#if LWIP_IPV6
        } else if (a.ss_family == AF_INET6) {
            struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&a;
            const uint8_t *b6 = (const uint8_t *)&v6->sin6_addr;
            static const uint8_t mapped[12] = { 0,0,0,0,0,0,0,0,0,0,0xff,0xff };
            if (!memcmp(b6, mapped, 12))
                snprintf(ip, sizeof(ip), "%u.%u.%u.%u", b6[12], b6[13], b6[14], b6[15]);
            else
                inet6_ntoa_r(v6->sin6_addr, ip, sizeof(ip));
            o->pport = ntohs(v6->sin6_port);
#endif
        }
        if (ip[0]) {
            o->has_peer = true;
            snprintf(o->peer, sizeof(o->peer), "%.17s:%u", ip, o->pport);
        }
    }
    return true;
}

/* A best guess at the owner, from the ports this firmware uses. */
static const char *who(const sk_info_t *s)
{
    if (s->type == SOCK_DGRAM) {
        if (s->lport == 53)  return "dns";
        if (s->pport == 123 || s->lport == 123) return "ntp";
        return "udp";               /* httpd control sockets, WireGuard */
    }
    if (s->type != SOCK_STREAM) return "raw";
    if (!s->has_peer) {
        if (s->lport == 80)  return "web listen";
        if (s->lport == 81)  return "mirror listen";
        if (s->lport == 502) return "bridge listen";
        return "tcp unconnected";
    }
    if (s->lport == 80)  return "web client";
    if (s->lport == 81)  return "mirror client";
    if (s->lport == 502) return "bridge client";
    if (s->pport == 502) return "modbus poll";
    if (s->pport == 1883 || s->pport == 8883) return "mqtt";
    if (s->pport == 443) return "https";
    return "tcp";
}

static int put(char *b, size_t cap, int o, const char *s)
{
    if (o < 0) return -1;
    size_t n = strlen(s);
    if ((size_t)o + n >= cap) return -1;
    memcpy(b + o, s, n + 1);
    return o + (int)n;
}

int sock_census_json(char *buf, size_t cap)
{
    const int first = LWIP_SOCKET_OFFSET, n = CONFIG_LWIP_MAX_SOCKETS;
    int used = 0, o = 0;
    char item[112];
    o = put(buf, cap, o, "{\"s\":[");
    for (int fd = first; fd < first + n; fd++) {
        sk_info_t s;
        if (!probe(fd, &s)) continue;
        const char *t = s.type == SOCK_STREAM ? "tcp" : s.type == SOCK_DGRAM ? "udp" : "raw";
        if (s.has_peer)
            snprintf(item, sizeof(item), "%s{\"fd\":%d,\"t\":\"%s\",\"l\":%u,\"p\":\"%s\",\"who\":\"%s\"}",
                     used ? "," : "", fd, t, s.lport, s.peer, who(&s));
        else
            snprintf(item, sizeof(item), "%s{\"fd\":%d,\"t\":\"%s\",\"l\":%u,\"who\":\"%s\"}",
                     used ? "," : "", fd, t, s.lport, who(&s));
        o = put(buf, cap, o, item);
        used++;
    }
    snprintf(item, sizeof(item), "],\"used\":%d,\"max\":%d}", used, n);
    return put(buf, cap, o, item);
}

static const char *volatile s_why;     /* pending request, NULL = none */

void sock_census_log(const char *why)
{
    s_why = why ? why : "census";
}

void sock_census_poll(void)
{
    static int64_t last_us;
    const char *why = s_why;
    if (!why) return;
    int64_t now = esp_timer_get_time();
    if (last_us && now - last_us < 30 * 1000000LL) return;   /* keep the request */
    last_us = now;
    s_why = NULL;

    const int first = LWIP_SOCKET_OFFSET, n = CONFIG_LWIP_MAX_SOCKETS;
    static EXT_RAM_BSS_ATTR char line[720];                 /* one caller: the MQTT task */
    int o = 0, used = 0;
    for (int fd = first; fd < first + n && o < (int)sizeof(line) - 48; fd++) {
        sk_info_t s;
        if (!probe(fd, &s)) continue;
        used++;
        o += snprintf(line + o, sizeof(line) - (size_t)o, " [%s %u%s%s]", who(&s), s.lport,
                      s.has_peer ? "<>" : "", s.has_peer ? s.peer : "");
    }
    ESP_LOGW(TAG, "%s -- %d/%d in use:%s", why, used, n, o ? line : " none");
}
