/*
 * dchmqttd - Custom-Daemon fuer den D-Link DCH-S150
 *
 *  - erkennt Bewegung ueber den Interrupt-Zaehler "PIR Motion Detection" in /proc/interrupts
 *  - publiziert per MQTT 3.1.1:  <base>/motion  ON|OFF   (retained)
 *                                <base>/state   JSON     (retained)
 *                                <base>/status  online|offline (retained, Last Will)
 *  - stellt die Uhr per SNTP
 *  - Webserver: passwortgeschuetzte Konfigurationsseite + REST (/api/status, /api/motion)
 *  - Reset-Knopf (Interrupt "Reset Factory Default"): WLAN-Daten loeschen, Neustart
 *
 * Statisch gebaut mit: zig cc -target mips-linux-musleabi -mcpu=mips32r2 -msoft-float -static
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <ctype.h>
#include <syslog.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netdb.h>

#ifndef VERSION
#define VERSION "1.0.0"
#endif

/* ------------------------------------------------------------------ Pfade */
static const char *P_CFG, *P_IRQ, *P_STACONF, *P_MODE, *P_PIRSENS, *P_ACTIVE;
static int HTTP_PORT, NOREBOOT;

static const char *envor(const char *k, const char *d) { const char *v = getenv(k); return v && *v ? v : d; }

/* --------------------------------------------------------------- Logging */
static int use_syslog;
static void logm(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    if (use_syslog) vsyslog(LOG_INFO, fmt, ap);
    else { vfprintf(stderr, fmt, ap); fputc('\n', stderr); }
    va_end(ap);
}

/* ---------------------------------------------------------- Konfiguration */
typedef struct {
    char wifi_ssid[64], wifi_psk[80];
    char mqtt_host[128], mqtt_user[64], mqtt_pass[80], mqtt_topic[128];
    char ntp_server[128], ui_pass[80];
    int mqtt_port, off_delay, pir_sens, api_public, telnet, pass_changed;
} cfg_t;
static cfg_t cfg;

static void cfg_defaults(cfg_t *c, const char *mac4) {
    memset(c, 0, sizeof *c);
    c->mqtt_port = 1883; c->off_delay = 30;
    snprintf(c->mqtt_topic, sizeof c->mqtt_topic, "dch-s150/%s", mac4);
    strcpy(c->ntp_server, "pool.ntp.org");
    strcpy(c->ui_pass, "admin");
}

#define CFG_STR(n) { #n, c->n, sizeof c->n, NULL }
#define CFG_INT(n) { #n, NULL, 0, &c->n }
struct cfgkey { const char *k; char *s; size_t sz; int *i; };

static int cfg_keys(cfg_t *c, struct cfgkey *out) {
    struct cfgkey t[] = {
        CFG_STR(wifi_ssid), CFG_STR(wifi_psk), CFG_STR(mqtt_host), CFG_STR(mqtt_user),
        CFG_STR(mqtt_pass), CFG_STR(mqtt_topic), CFG_STR(ntp_server), CFG_STR(ui_pass),
        CFG_INT(mqtt_port), CFG_INT(off_delay), CFG_INT(pir_sens), CFG_INT(api_public),
        CFG_INT(telnet), CFG_INT(pass_changed),
    };
    memcpy(out, t, sizeof t);
    return sizeof t / sizeof t[0];
}

static void cfg_load(cfg_t *c) {
    FILE *f = fopen(P_CFG, "r");
    if (!f) return;
    struct cfgkey k[20]; int n = cfg_keys(c, k);
    char line[512];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        for (int i = 0; i < n; i++) if (!strcmp(line, k[i].k)) {
            if (k[i].s) snprintf(k[i].s, k[i].sz, "%s", eq + 1);
            else *k[i].i = atoi(eq + 1);
        }
    }
    fclose(f);
}

static int write_file_atomic(const char *path, const char *data) {
    char tmp[256]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    size_t len = strlen(data);
    if (write(fd, data, len) != (ssize_t)len) { close(fd); return -1; }
    fsync(fd); close(fd);
    if (rename(tmp, path)) return -1;
    sync();
    return 0;
}

static int cfg_save(cfg_t *c) {
    char buf[4096]; size_t o = 0;
    struct cfgkey k[20]; int n = cfg_keys(c, k);
    for (int i = 0; i < n; i++) {
        if (k[i].s) o += snprintf(buf + o, sizeof buf - o, "%s=%s\n", k[i].k, k[i].s);
        else o += snprintf(buf + o, sizeof buf - o, "%s=%d\n", k[i].k, *k[i].i);
    }
    return write_file_atomic(P_CFG, buf);
}

/* wpa_supplicant-Konfiguration: SSID als Hex (robust gegen Sonderzeichen) */
static int write_staconf(cfg_t *c) {
    if (!c->wifi_ssid[0]) { unlink(P_STACONF); sync(); return 0; }
    char hex[160] = ""; for (size_t i = 0; c->wifi_ssid[i] && i < 32; i++)
        sprintf(hex + 2 * i, "%02x", (unsigned char)c->wifi_ssid[i]);
    char buf[512], psk[100];
    size_t pl = strlen(c->wifi_psk);
    int rawhex = pl == 64; for (size_t i = 0; rawhex && i < 64; i++) rawhex = isxdigit((unsigned char)c->wifi_psk[i]);
    if (pl == 0) snprintf(psk, sizeof psk, " key_mgmt=NONE\n");
    else if (rawhex) snprintf(psk, sizeof psk, " psk=%s\n", c->wifi_psk);
    else snprintf(psk, sizeof psk, " psk=\"%s\"\n", c->wifi_psk);
    snprintf(buf, sizeof buf,
             "ctrl_interface=/var/run/wpa_supplicant\nap_scan=1\nnetwork={\n scan_ssid=1\n ssid=%s\n%s}\n",
             hex, psk);
    return write_file_atomic(P_STACONF, buf);
}

/* ------------------------------------------------------------- Zustand */
static char mode[16] = "sta", mac4[8] = "0000", ifname[16] = "ath1";
static int motion;                 /* aktueller Zustand */
static double last_motion_mono;    /* 0 = noch nie */
static long long irq_pir = -1, irq_reset = -1;
static int time_valid;
static double next_ntp, reset_pending_at, reboot_at;
static int mqtt_fd = -1;
static double mqtt_next_try, mqtt_last_tx, mqtt_last_rx, mqtt_backoff = 5;
static int http_fd = -1;
static double http_next_bind;

static double mono(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void do_reboot(void) {
    logm("Neustart");
    sync();
    if (NOREBOOT) { logm("(NOREBOOT gesetzt, kein echter Neustart)"); exit(0); }
    sleep(1);
    reboot(RB_AUTOBOOT);
}

/* ------------------------------------------------------- Systeminfos */
static int read_irq(const char *name, long long *out) {
    FILE *f = fopen(P_IRQ, "r"); if (!f) return -1;
    char line[256]; int ok = -1;
    while (fgets(line, sizeof line, f)) if (strstr(line, name)) {
        char *p = strchr(line, ':'); if (p) { *out = atoll(p + 1); ok = 0; }
        break;
    }
    fclose(f); return ok;
}

static void get_ip(char *out, size_t sz) {
    out[0] = 0; (void)sz;
    int s = socket(AF_INET, SOCK_DGRAM, 0); if (s < 0) return;
    struct ifreq ifr; memset(&ifr, 0, sizeof ifr);
    snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifname);
    if (!ioctl(s, SIOCGIFADDR, &ifr))
        snprintf(out, sz, "%s", inet_ntoa(((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr));
    close(s);
}

static int get_rssi(int *rssi) {
    FILE *f = fopen("/proc/net/wireless", "r"); if (!f) return -1;
    char line[256]; int ok = -1;
    while (fgets(line, sizeof line, f)) {
        char *p = line; while (*p == ' ') p++;
        if (!strncmp(p, ifname, strlen(ifname)) && p[strlen(ifname)] == ':') {
            int st; float q, lvl;
            if (sscanf(p + strlen(ifname) + 1, "%x %f %f", &st, &q, &lvl) == 3) { *rssi = (int)lvl; ok = 0; }
        }
    }
    fclose(f); return ok;
}

static long uptime_s(void) {
    FILE *f = fopen("/proc/uptime", "r"); double u = 0;
    if (f) { if (fscanf(f, "%lf", &u) != 1) u = 0; fclose(f); }
    return (long)u;
}

static void read_mac4(void) {
    char p[64]; FILE *f = NULL;
    const char *ifs[] = { "br0", "ath1", "ath0", "eth1" };
    for (int i = 0; i < 4 && !f; i++) { snprintf(p, sizeof p, "/sys/class/net/%s/address", ifs[i]); f = fopen(p, "r"); }
    if (!f) return;
    char mac[32] = ""; if (fgets(mac, sizeof mac, f)) {
        mac[strcspn(mac, "\r\n")] = 0;
        if (strlen(mac) >= 17) snprintf(mac4, sizeof mac4, "%c%c%c%c", toupper(mac[12]), toupper(mac[13]), toupper(mac[15]), toupper(mac[16]));
    }
    fclose(f);
}

static void iso_time(time_t t, char *out, size_t sz) {
    struct tm tm; gmtime_r(&t, &tm); strftime(out, sz, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

static time_t last_motion_wall(void) {
    if (!last_motion_mono || !time_valid) return 0;
    return time(NULL) - (time_t)(mono() - last_motion_mono);
}

/* Gemeinsamer Statusblock als JSON (fuer MQTT state und REST) */
static void status_json(char *b, size_t sz, int full) {
    char ip[32], ts[32] = "", now_s[32] = "";
    get_ip(ip, sizeof ip);
    int rssi = 0, have_rssi = !get_rssi(&rssi);
    time_t lw = last_motion_wall();
    if (lw) iso_time(lw, ts, sizeof ts);
    if (time_valid) iso_time(time(NULL), now_s, sizeof now_s);
    size_t o = snprintf(b, sz, "{\"motion\":%s", motion ? "true" : "false");
    if (lw) o += snprintf(b + o, sz - o, ",\"last_motion\":\"%s\",\"last_motion_ts\":%lld", ts, (long long)lw);
    else o += snprintf(b + o, sz - o, ",\"last_motion\":null,\"last_motion_ts\":null");
    if (full) {
        if (last_motion_mono) o += snprintf(b + o, sz - o, ",\"seconds_since_motion\":%ld", (long)(mono() - last_motion_mono));
        else o += snprintf(b + o, sz - o, ",\"seconds_since_motion\":null");
        o += snprintf(b + o, sz - o, ",\"mqtt_connected\":%s,\"time_synced\":%s",
                      mqtt_fd >= 0 ? "true" : "false", time_valid ? "true" : "false");
        if (time_valid) o += snprintf(b + o, sz - o, ",\"time\":\"%s\"", now_s);
        o += snprintf(b + o, sz - o, ",\"mode\":\"%s\",\"pir_irq_count\":%lld,\"version\":\"%s\"", mode, irq_pir, VERSION);
    }
    o += snprintf(b + o, sz - o, ",\"ip\":\"%s\"", ip);
    if (have_rssi) o += snprintf(b + o, sz - o, ",\"rssi\":%d", rssi);
    snprintf(b + o, sz - o, ",\"uptime\":%ld}", uptime_s());
}

/* ------------------------------------------------------------------ MQTT */
static int put_str(unsigned char *b, const char *s) {
    size_t l = strlen(s); b[0] = l >> 8; b[1] = l & 0xff; memcpy(b + 2, s, l); return 2 + l;
}
static int put_len(unsigned char *b, size_t l) {
    int n = 0; do { unsigned char d = l % 128; l /= 128; if (l) d |= 128; b[n++] = d; } while (l); return n;
}
static void mqtt_close(const char *why) {
    if (mqtt_fd >= 0) { logm("MQTT getrennt: %s", why); close(mqtt_fd); }
    mqtt_fd = -1;
    mqtt_next_try = mono() + mqtt_backoff;
    mqtt_backoff = mqtt_backoff * 2 > 60 ? 60 : mqtt_backoff * 2;
}
static int mqtt_send(const unsigned char *b, size_t l) {
    if (mqtt_fd < 0) return -1;
    while (l) {
        ssize_t n = send(mqtt_fd, b, l, MSG_NOSIGNAL);
        if (n <= 0) { mqtt_close("Sendefehler"); return -1; }
        b += n; l -= n;
    }
    mqtt_last_tx = mono();
    return 0;
}
static void topic(char *out, size_t sz, const char *sub) { snprintf(out, sz, "%s/%s", cfg.mqtt_topic, sub); }

static void mqtt_publish(const char *sub, const char *payload, int retain) {
    if (mqtt_fd < 0) return;
    char t[200]; topic(t, sizeof t, sub);
    size_t pl = strlen(payload), rl = 2 + strlen(t) + pl;
    unsigned char *b = malloc(rl + 8); if (!b) return;
    int o = 0; b[o++] = 0x30 | (retain ? 1 : 0);
    o += put_len(b + o, rl); o += put_str(b + o, t);
    memcpy(b + o, payload, pl); o += pl;
    mqtt_send(b, o); free(b);
}

static void publish_state(void) {
    char j[512]; status_json(j, sizeof j, 0);
    mqtt_publish("motion", motion ? "ON" : "OFF", 1);
    mqtt_publish("state", j, 1);
}

static void mqtt_connect(void) {
    mqtt_next_try = mono() + mqtt_backoff;
    if (!cfg.mqtt_host[0]) return;
    char port[8]; snprintf(port, sizeof port, "%d", cfg.mqtt_port);
    struct addrinfo hints = { 0 }, *res = NULL;
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(cfg.mqtt_host, port, &hints, &res) || !res) { logm("MQTT: Host %s nicht aufloesbar", cfg.mqtt_host); mqtt_close("DNS"); return; }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    int r = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (r && errno != EINPROGRESS) { close(fd); mqtt_close("connect"); return; }
    fd_set w; FD_ZERO(&w); FD_SET(fd, &w);
    struct timeval tv = { 3, 0 };
    int err = 0; socklen_t el = sizeof err;
    if (select(fd + 1, NULL, &w, NULL, &tv) <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) || err) {
        close(fd); logm("MQTT: Verbindung zu %s:%d fehlgeschlagen", cfg.mqtt_host, cfg.mqtt_port); mqtt_close("connect"); return;
    }
    fcntl(fd, F_SETFL, 0);
    struct timeval to = { 3, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof to);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &to, sizeof to);
    int one = 1; setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

    char cid[32], will[200]; snprintf(cid, sizeof cid, "dchs150-%s", mac4); topic(will, sizeof will, "status");
    unsigned char b[1024], v[1024]; int o = 0;
    unsigned char flags = 0x02 | 0x04 | 0x20;           /* clean session, will, will retain */
    if (cfg.mqtt_user[0]) flags |= 0x80;
    if (cfg.mqtt_user[0] && cfg.mqtt_pass[0]) flags |= 0x40;
    o += put_str(v + o, "MQTT"); v[o++] = 4; v[o++] = flags; v[o++] = 0; v[o++] = 60;
    o += put_str(v + o, cid); o += put_str(v + o, will); o += put_str(v + o, "offline");
    if (flags & 0x80) o += put_str(v + o, cfg.mqtt_user);
    if (flags & 0x40) o += put_str(v + o, cfg.mqtt_pass);
    int h = 0; b[h++] = 0x10; h += put_len(b + h, o); memcpy(b + h, v, o);
    mqtt_fd = fd;
    if (mqtt_send(b, h + o)) return;
    unsigned char ack[4];
    if (recv(fd, ack, 4, MSG_WAITALL) != 4 || ack[0] != 0x20 || ack[3] != 0) {
        logm("MQTT: CONNACK fehlt oder abgelehnt (Code %d) - Benutzer/Passwort pruefen", ack[3]);
        mqtt_close("CONNACK"); return;
    }
    struct timeval nb = { 0, 0 }; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &nb, sizeof nb);
    mqtt_backoff = 5; mqtt_last_rx = mono();
    logm("MQTT verbunden mit %s:%d", cfg.mqtt_host, cfg.mqtt_port);
    mqtt_publish("status", "online", 1);
    publish_state();
}

static void mqtt_poll_rx(void) {
    unsigned char buf[512];
    ssize_t n = recv(mqtt_fd, buf, sizeof buf, MSG_DONTWAIT);
    if (n == 0) { mqtt_close("Broker hat getrennt"); return; }
    if (n > 0) mqtt_last_rx = mono();         /* Inhalt (PINGRESP o.ae.) wird ignoriert */
}

static void mqtt_tick(void) {
    double t = mono();
    if (mqtt_fd < 0) { if (t >= mqtt_next_try) mqtt_connect(); return; }
    if (t - mqtt_last_tx > 30) { unsigned char p[2] = { 0xC0, 0 }; mqtt_send(p, 2); }
    if (mqtt_fd >= 0 && t - mqtt_last_rx > 95) mqtt_close("Keepalive-Timeout");
}

/* ------------------------------------------------------------------- NTP */
static void ntp_sync(void) {
    next_ntp = mono() + (time_valid ? 6 * 3600 : 30);
    if (!cfg.ntp_server[0]) return;
    struct addrinfo hints = { 0 }, *res = NULL;
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(cfg.ntp_server, "123", &hints, &res) || !res) { logm("NTP: %s nicht aufloesbar", cfg.ntp_server); return; }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    unsigned char pkt[48] = { 0x23 };
    struct timeval to = { 2, 0 }; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof to);
    if (sendto(fd, pkt, 48, 0, res->ai_addr, res->ai_addrlen) == 48 && recv(fd, pkt, 48, 0) == 48 && (pkt[0] & 7) == 4) {
        unsigned long secs = ((unsigned long)pkt[40] << 24) | (pkt[41] << 16) | (pkt[42] << 8) | pkt[43];
        unsigned long frac = ((unsigned long)pkt[44] << 24) | (pkt[45] << 16) | (pkt[46] << 8) | pkt[47];
        if (secs > 2208988800UL) {
            struct timeval tv = { (time_t)(secs - 2208988800UL), (suseconds_t)((frac >> 12) & 0xFFFFF) };
            if (tv.tv_usec > 999999) tv.tv_usec = 999999;
            if (!settimeofday(&tv, NULL) || NOREBOOT) {
                if (!time_valid) logm("NTP: Uhr gestellt (%s)", cfg.ntp_server);
                time_valid = 1; next_ntp = mono() + 6 * 3600;
            }
        }
    } else logm("NTP: keine Antwort von %s", cfg.ntp_server);
    close(fd); freeaddrinfo(res);
}

/* ---------------------------------------------------------- PIR / Reset */
static void apply_pir_sens(void) {
    if (cfg.pir_sens <= 0) return;
    FILE *f = fopen(P_PIRSENS, "w");
    if (f) { fprintf(f, "%d\n", cfg.pir_sens); fclose(f); logm("PIR-Empfindlichkeit auf %d gesetzt", cfg.pir_sens); }
}

static void sensor_tick(void) {
    long long c;
    if (!read_irq("PIR Motion Detection", &c)) {
        if (irq_pir >= 0 && c != irq_pir) {
            last_motion_mono = mono();
            if (!motion) { motion = 1; logm("Bewegung erkannt"); publish_state(); }
        }
        irq_pir = c;
    }
    int off = cfg.off_delay < 1 ? 1 : cfg.off_delay;
    if (motion && mono() - last_motion_mono >= off) { motion = 0; logm("Keine Bewegung mehr"); publish_state(); }

    if (!read_irq("Reset Factory Default", &c)) {
        if (irq_reset >= 0 && c != irq_reset && !reset_pending_at) {
            logm("Reset-Knopf: WLAN-Daten werden geloescht");
            reset_pending_at = mono() + 2;
        }
        irq_reset = c;
    }
    if (reset_pending_at && mono() >= reset_pending_at) {
        cfg.wifi_ssid[0] = cfg.wifi_psk[0] = 0;
        cfg_save(&cfg); write_staconf(&cfg);
        do_reboot();
    }
}

/* ------------------------------------------------------------------ HTTP */
static int b64val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}
static void b64dec(const char *in, char *out, size_t sz) {
    size_t o = 0; int acc = 0, bits = 0;
    for (; *in && *in != '='; in++) {
        int v = b64val(*in); if (v < 0) continue;
        acc = (acc << 6) | v; bits += 6;
        if (bits >= 8) { bits -= 8; if (o + 1 < sz) out[o++] = (acc >> bits) & 0xff; }
    }
    out[o] = 0;
}
static void urldec(char *s) {
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') *o++ = ' ';
        else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char h[3] = { s[1], s[2], 0 }; *o++ = (char)strtol(h, NULL, 16); s += 2;
        } else *o++ = *s;
    }
    *o = 0;
}
/* Formularfeld holen; Steuerzeichen (z.B. Zeilenumbrueche) werden entfernt */
static int form_get(const char *body, const char *name, char *out, size_t sz) {
    size_t nl = strlen(name); const char *p = body;
    while (p && *p) {
        if (!strncmp(p, name, nl) && p[nl] == '=') {
            const char *v = p + nl + 1, *e = strchr(v, '&');
            size_t l = e ? (size_t)(e - v) : strlen(v);
            char tmp[1024]; if (l >= sizeof tmp) l = sizeof tmp - 1;
            memcpy(tmp, v, l); tmp[l] = 0; urldec(tmp);
            size_t j = 0; for (size_t i = 0; tmp[i] && j + 1 < sz; i++) if ((unsigned char)tmp[i] >= 0x20) out[j++] = tmp[i];
            out[j] = 0; return 1;
        }
        p = strchr(p, '&'); if (p) p++;
    }
    out[0] = 0; return 0;
}

typedef struct { char *b; size_t o, sz; } sbuf;
static void sb(sbuf *s, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(s->b + s->o, s->sz - s->o, fmt, ap);
    va_end(ap);
    if (n > 0) s->o = s->o + n >= s->sz ? s->sz - 1 : s->o + n;
}
static void sb_esc(sbuf *s, const char *t) {
    for (; *t; t++) switch (*t) {
        case '<': sb(s, "&lt;"); break; case '>': sb(s, "&gt;"); break;
        case '&': sb(s, "&amp;"); break; case '"': sb(s, "&quot;"); break;
        default: sb(s, "%c", *t);
    }
}

static void http_send(int fd, const char *status, const char *ctype, const char *extra, const char *body) {
    char h[512]; size_t bl = strlen(body);
    int n = snprintf(h, sizeof h, "HTTP/1.0 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n%s\r\n",
                     status, ctype, bl, extra ? extra : "");
    send(fd, h, n, MSG_NOSIGNAL);
    for (size_t o = 0; o < bl;) { ssize_t w = send(fd, body + o, bl - o, MSG_NOSIGNAL); if (w <= 0) break; o += w; }
}

static const char *CSS =
    "<meta name=viewport content='width=device-width,initial-scale=1'><style>"
    ":root{--bg:#f6f7f9;--fg:#1d2330;--card:#fff;--line:#d8dce3;--acc:#2f6fdb;--mut:#667085}"
    "@media(prefers-color-scheme:dark){:root{--bg:#14171c;--fg:#e6e8ec;--card:#1d2128;--line:#343a44;--acc:#6b9bff;--mut:#9aa3b2}}"
    "body{font:15px/1.45 system-ui,sans-serif;background:var(--bg);color:var(--fg);margin:0;padding:16px}"
    "main{max-width:560px;margin:auto}h1{font-size:20px}h2{font-size:15px;margin:0 0 8px;color:var(--mut);text-transform:uppercase;letter-spacing:.04em}"
    "section{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:14px;margin:12px 0}"
    "label{display:block;margin:8px 0 2px;font-size:13px;color:var(--mut)}"
    "input[type=text],input[type=password],input[type=number]{width:100%;box-sizing:border-box;padding:8px;border:1px solid var(--line);border-radius:6px;background:var(--bg);color:var(--fg);font:inherit}"
    ".chk{display:flex;gap:8px;align-items:center;margin-top:10px}.chk label{margin:0;color:var(--fg)}"
    "button{background:var(--acc);color:#fff;border:0;border-radius:6px;padding:9px 16px;font:inherit;cursor:pointer;margin-top:12px}"
    "button.sec{background:transparent;color:var(--acc);border:1px solid var(--acc)}"
    "table{width:100%;border-collapse:collapse;font-size:14px}td{padding:3px 0;vertical-align:top}td:first-child{color:var(--mut);width:45%}"
    ".hint{font-size:12px;color:var(--mut);margin-top:4px}.ok{color:#1a9b52}.bad{color:#d14343}</style>";

static void page_wrap(sbuf *s, const char *title) {
    sb(s, "<!doctype html><html lang=de><head><meta charset=utf-8><title>%s</title>%s</head><body><main><h1>%s</h1>", title, CSS, title);
}

static void page_password(int fd, const char *msg) {
    char buf[8192]; sbuf s = { buf, 0, sizeof buf };
    page_wrap(&s, "DCH-S150 &ndash; Passwort festlegen");
    if (msg) sb(&s, "<p class=bad>%s</p>", msg);
    sb(&s, "<section><p>Bitte zuerst ein eigenes Passwort f&uuml;r die Weboberfl&auml;che festlegen (Benutzer bleibt <b>admin</b>, mindestens 6 Zeichen).</p>"
           "<form method=post action=/password><label>Neues Passwort</label><input type=password name=pw1 autocomplete=new-password>"
           "<label>Wiederholen</label><input type=password name=pw2 autocomplete=new-password><button>Speichern</button></form></section></main></body></html>");
    http_send(fd, "200 OK", "text/html; charset=utf-8", NULL, buf);
}

static void field(sbuf *s, const char *label, const char *type, const char *name, const char *val, const char *hint) {
    sb(s, "<label>%s</label><input type=%s name=%s value=\"", label, type, name);
    sb_esc(s, val);
    sb(s, "\">");
    if (hint) sb(s, "<div class=hint>%s</div>", hint);
}

static void page_main(int fd, const char *msg) {
    char buf[16384]; sbuf s = { buf, 0, sizeof buf };
    char ip[32], ts[32] = "-", now_s[32] = "nicht synchronisiert", n[16];
    get_ip(ip, sizeof ip);
    time_t lw = last_motion_wall(); if (lw) iso_time(lw, ts, sizeof ts);
    if (time_valid) iso_time(time(NULL), now_s, sizeof now_s);
    int rssi = 0, hr = !get_rssi(&rssi);
    page_wrap(&s, "DCH-S150");
    if (msg) sb(&s, "<p class=ok>%s</p>", msg);
    sb(&s, "<section><h2>Status</h2><table>"
           "<tr><td>Bewegung</td><td>%s</td></tr><tr><td>Letzte Bewegung (UTC)</td><td>%s</td></tr>"
           "<tr><td>MQTT</td><td class=%s>%s</td></tr><tr><td>Modus</td><td>%s</td></tr>"
           "<tr><td>IP-Adresse</td><td>%s</td></tr>",
       motion ? "<b>ja</b>" : "nein", ts, mqtt_fd >= 0 ? "ok" : "bad",
       mqtt_fd >= 0 ? "verbunden" : (cfg.mqtt_host[0] ? "nicht verbunden" : "nicht konfiguriert"),
       strcmp(mode, "setup") ? "WLAN-Client" : "Setup-WLAN", ip[0] ? ip : "-");
    if (hr) sb(&s, "<tr><td>Signal</td><td>%d dBm</td></tr>", rssi);
    sb(&s, "<tr><td>Uhrzeit (UTC)</td><td>%s</td></tr><tr><td>Laufzeit</td><td>%ld min</td></tr><tr><td>Version</td><td>%s</td></tr></table></section>",
       now_s, uptime_s() / 60, VERSION);

    sb(&s, "<form method=post action=/save><section><h2>WLAN</h2>");
    field(&s, "SSID (nur 2,4 GHz)", "text", "wifi_ssid", cfg.wifi_ssid, NULL);
    field(&s, "Passwort", "password", "wifi_psk", "", cfg.wifi_psk[0] ? "Leer lassen = unver&auml;ndert. &Auml;nderungen am WLAN starten das Ger&auml;t neu." : "&Auml;nderungen am WLAN starten das Ger&auml;t neu.");
    sb(&s, "</section><section><h2>MQTT</h2>");
    field(&s, "Broker (IP oder Hostname)", "text", "mqtt_host", cfg.mqtt_host, NULL);
    snprintf(n, sizeof n, "%d", cfg.mqtt_port); field(&s, "Port", "number", "mqtt_port", n, NULL);
    field(&s, "Benutzer (optional)", "text", "mqtt_user", cfg.mqtt_user, NULL);
    field(&s, "Passwort (optional)", "password", "mqtt_pass", "", cfg.mqtt_pass[0] ? "Leer lassen = unver&auml;ndert." : NULL);
    sb(&s, "<div class=chk><input type=checkbox name=mqtt_pass_clear id=mpc value=1><label for=mpc>MQTT-Passwort l&ouml;schen</label></div>");
    field(&s, "Basis-Topic", "text", "mqtt_topic", cfg.mqtt_topic, "Publiziert: &lt;topic&gt;/motion (ON/OFF), /state (JSON), /status (online/offline). Alle retained.");
    snprintf(n, sizeof n, "%d", cfg.off_delay); field(&s, "Ruhezeit bis OFF (Sekunden)", "number", "off_delay", n, NULL);
    sb(&s, "</section><section><h2>Sensor &amp; System</h2>");
    snprintf(n, sizeof n, "%d", cfg.pir_sens); field(&s, "PIR-Empfindlichkeit (0 = Werkseinstellung belassen)", "number", "pir_sens", n, "Experimentell: Werkswert ist 50.");
    field(&s, "NTP-Server", "text", "ntp_server", cfg.ntp_server, NULL);
    sb(&s, "<div class=chk><input type=checkbox name=api_public id=ap value=1%s><label for=ap>REST-Status ohne Passwort abrufbar</label></div>", cfg.api_public ? " checked" : "");
    sb(&s, "<div class=chk><input type=checkbox name=telnet id=tn value=1%s><label for=tn>Telnet aktivieren (ohne Passwort! nur zur Fehlersuche, Neustart n&ouml;tig)</label></div>", cfg.telnet ? " checked" : "");
    sb(&s, "<button>Speichern</button></section></form>");
    sb(&s, "<section><h2>Passwort der Weboberfl&auml;che</h2><form method=post action=/password>"
           "<label>Neues Passwort</label><input type=password name=pw1 autocomplete=new-password>"
           "<label>Wiederholen</label><input type=password name=pw2 autocomplete=new-password><button class=sec>Passwort &auml;ndern</button></form></section>");
    sb(&s, "<section><h2>REST</h2><div class=hint>GET /api/status (JSON) &middot; GET /api/motion (ON/OFF)</div>"
           "<form method=post action=/reboot><button class=sec>Neu starten</button></form></section></main></body></html>");
    http_send(fd, "200 OK", "text/html; charset=utf-8", NULL, buf);
}

static void page_msg(int fd, const char *title, const char *msg, int refresh) {
    char buf[4096]; sbuf s = { buf, 0, sizeof buf };
    page_wrap(&s, title);
    sb(&s, "<section><p>%s</p></section></main></body></html>", msg);
    char hdr[64]; snprintf(hdr, sizeof hdr, "Refresh: %d; url=/\r\n", refresh);
    http_send(fd, "200 OK", "text/html; charset=utf-8", refresh ? hdr : NULL, buf);
}

static void handle_save(int fd, const char *body) {
    cfg_t old = cfg; char v[256];
    form_get(body, "wifi_ssid", cfg.wifi_ssid, sizeof cfg.wifi_ssid);
    if (form_get(body, "wifi_psk", v, sizeof v) && v[0]) snprintf(cfg.wifi_psk, sizeof cfg.wifi_psk, "%s", v);
    if (!cfg.wifi_ssid[0]) cfg.wifi_psk[0] = 0;
    size_t pl = strlen(cfg.wifi_psk);
    if (pl && (pl < 8 || pl > 64)) { cfg = old; page_main(fd, NULL); return; }
    form_get(body, "mqtt_host", cfg.mqtt_host, sizeof cfg.mqtt_host);
    if (form_get(body, "mqtt_port", v, sizeof v)) { int p = atoi(v); cfg.mqtt_port = p > 0 && p < 65536 ? p : 1883; }
    form_get(body, "mqtt_user", cfg.mqtt_user, sizeof cfg.mqtt_user);
    if (form_get(body, "mqtt_pass", v, sizeof v) && v[0]) snprintf(cfg.mqtt_pass, sizeof cfg.mqtt_pass, "%s", v);
    if (form_get(body, "mqtt_pass_clear", v, sizeof v)) cfg.mqtt_pass[0] = 0;
    form_get(body, "mqtt_topic", cfg.mqtt_topic, sizeof cfg.mqtt_topic);
    while (strlen(cfg.mqtt_topic) && cfg.mqtt_topic[strlen(cfg.mqtt_topic) - 1] == '/') cfg.mqtt_topic[strlen(cfg.mqtt_topic) - 1] = 0;
    if (!cfg.mqtt_topic[0]) snprintf(cfg.mqtt_topic, sizeof cfg.mqtt_topic, "dch-s150/%s", mac4);
    if (form_get(body, "off_delay", v, sizeof v)) { int d = atoi(v); cfg.off_delay = d < 1 ? 1 : d > 86400 ? 86400 : d; }
    if (form_get(body, "pir_sens", v, sizeof v)) { int d = atoi(v); cfg.pir_sens = d < 0 ? 0 : d > 100 ? 100 : d; }
    form_get(body, "ntp_server", cfg.ntp_server, sizeof cfg.ntp_server);
    cfg.api_public = form_get(body, "api_public", v, sizeof v);
    cfg.telnet = form_get(body, "telnet", v, sizeof v);

    if (cfg_save(&cfg)) { page_msg(fd, "Fehler", "Konfiguration konnte nicht gespeichert werden.", 0); return; }
    int wifi_changed = strcmp(old.wifi_ssid, cfg.wifi_ssid) || strcmp(old.wifi_psk, cfg.wifi_psk);
    if (wifi_changed) write_staconf(&cfg);
    if (wifi_changed || old.telnet != cfg.telnet) {
        page_msg(fd, "Gespeichert", "Einstellungen gespeichert. Das Ger&auml;t startet neu und verbindet sich mit dem WLAN. "
                 "Die Seite ist danach unter der neuen IP-Adresse erreichbar (siehe Router).", 0);
        reboot_at = mono() + 2; return;
    }
    if (strcmp(old.mqtt_host, cfg.mqtt_host) || old.mqtt_port != cfg.mqtt_port || strcmp(old.mqtt_user, cfg.mqtt_user) ||
        strcmp(old.mqtt_pass, cfg.mqtt_pass) || strcmp(old.mqtt_topic, cfg.mqtt_topic)) {
        if (mqtt_fd >= 0) { mqtt_publish("status", "offline", 1); close(mqtt_fd); mqtt_fd = -1; }
        mqtt_backoff = 5; mqtt_next_try = 0;
    }
    if (old.pir_sens != cfg.pir_sens) apply_pir_sens();
    if (strcmp(old.ntp_server, cfg.ntp_server)) next_ntp = 0;
    page_msg(fd, "Gespeichert", "Einstellungen gespeichert.", 2);
}

static void handle_http(int fd) {
    struct timeval to = { 3, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof to);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &to, sizeof to);
    char req[12288]; size_t len = 0; char *hend = NULL;
    while (len < sizeof req - 1) {
        ssize_t n = recv(fd, req + len, sizeof req - 1 - len, 0);
        if (n <= 0) break;
        len += n; req[len] = 0;
        if ((hend = strstr(req, "\r\n\r\n"))) {
            char *cl = strcasestr(req, "\r\nContent-Length:");
            size_t want = cl && cl < hend ? (size_t)atol(cl + 17) : 0;
            if (want > 4096) want = 4096;
            if (len - (hend + 4 - req) >= want) break;
        }
    }
    if (!hend) return;
    *hend = 0; char *body = hend + 4;
    char method[8] = "", path[128] = "";
    sscanf(req, "%7s %127s", method, path);
    char *q = strchr(path, '?'); if (q) *q = 0;

    /* Authentifizierung */
    int authed = 0;
    char *ah = strcasestr(req, "\r\nAuthorization: Basic ");
    if (ah) {
        char tok[256], dec[256]; sscanf(ah + 23, "%255s", tok); b64dec(tok, dec, sizeof dec);
        char want[128]; snprintf(want, sizeof want, "admin:%s", cfg.ui_pass);
        authed = !strcmp(dec, want);
    }
    int is_api = !strncmp(path, "/api/", 5);
    if (!authed && !(is_api && cfg.api_public && cfg.pass_changed)) {
        http_send(fd, "401 Unauthorized", "text/plain; charset=utf-8", "WWW-Authenticate: Basic realm=\"DCH-S150\"\r\n",
                  "Anmeldung erforderlich (Benutzer admin)\n");
        return;
    }
    if (authed && !is_api) { int t = open(P_ACTIVE, O_WRONLY | O_CREAT, 0600); if (t >= 0) close(t); }

    if (!strcmp(path, "/api/status")) { char j[1024]; status_json(j, sizeof j, 1); strcat(j, "\n"); http_send(fd, "200 OK", "application/json", "Access-Control-Allow-Origin: *\r\n", j); return; }
    if (!strcmp(path, "/api/motion")) { http_send(fd, "200 OK", "text/plain", "Access-Control-Allow-Origin: *\r\n", motion ? "ON\n" : "OFF\n"); return; }

    if (!strcmp(method, "POST") && !strcmp(path, "/password")) {
        char a[100], b[100]; form_get(body, "pw1", a, sizeof a); form_get(body, "pw2", b, sizeof b);
        const char *err = strlen(a) < 6 ? "Mindestens 6 Zeichen." : strcmp(a, b) ? "Die Passw&ouml;rter stimmen nicht &uuml;berein." :
                          strchr(a, ':') ? "Doppelpunkt ist nicht erlaubt." : NULL;
        if (err) { if (cfg.pass_changed) page_main(fd, NULL); else page_password(fd, err); return; }
        snprintf(cfg.ui_pass, sizeof cfg.ui_pass, "%s", a); cfg.pass_changed = 1; cfg_save(&cfg);
        logm("Passwort der Weboberflaeche geaendert");
        page_msg(fd, "Passwort gespeichert", "Neues Passwort gespeichert. Bitte <a href=/>neu anmelden</a> (Benutzer admin).", 0);
        return;
    }
    if (!cfg.pass_changed) { page_password(fd, NULL); return; }
    if (!strcmp(method, "POST") && !strcmp(path, "/save")) { handle_save(fd, body); return; }
    if (!strcmp(method, "POST") && !strcmp(path, "/reboot")) { page_msg(fd, "Neustart", "Das Ger&auml;t startet neu &hellip;", 0); reboot_at = mono() + 2; return; }
    if (!strcmp(path, "/")) { page_main(fd, NULL); return; }
    http_send(fd, "404 Not Found", "text/plain", NULL, "Nicht gefunden\n");
}

static void http_bind(void) {
    http_next_bind = mono() + 5;
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { 0 }; a.sin_family = AF_INET; a.sin_port = htons(HTTP_PORT); a.sin_addr.s_addr = INADDR_ANY;
    if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 4)) { close(fd); return; }
    http_fd = fd; logm("Webserver auf Port %d", HTTP_PORT);
}

/* ------------------------------------------------------------------ main */
int main(int argc, char **argv) {
    (void)argc; (void)argv;
    P_CFG = envor("DCH_CFG", "/dch/mod/config");
    P_STACONF = envor("DCH_STACONF", "/dch/mod/sta.conf");
    P_IRQ = envor("DCH_IRQ", "/proc/interrupts");
    P_MODE = envor("DCH_MODE", "/tmp/dch_mode");
    P_PIRSENS = envor("DCH_PIRSENS", "/proc/pir_sensitivity");
    P_ACTIVE = envor("DCH_ACTIVE", "/tmp/ui_active");
    HTTP_PORT = atoi(envor("DCH_PORT", "80"));
    NOREBOOT = getenv("DCH_NOREBOOT") != NULL;
    use_syslog = getenv("DCH_STDERR") == NULL;
    if (use_syslog) openlog("dchmqttd", LOG_PID, LOG_DAEMON);
    signal(SIGPIPE, SIG_IGN);

    FILE *mf = fopen(P_MODE, "r");
    if (mf) { if (fgets(mode, sizeof mode, mf)) mode[strcspn(mode, "\r\n")] = 0; fclose(mf); }
    int setup = !strcmp(mode, "setup");
    if (setup) strcpy(ifname, "br0");
    read_mac4();
    cfg_defaults(&cfg, mac4);
    cfg_load(&cfg);
    time_valid = time(NULL) > 1700000000;
    logm("dchmqttd %s startet, Modus %s, Topic %s", VERSION, mode, cfg.mqtt_topic);
    apply_pir_sens();
    sensor_tick();

    for (;;) {
        double t = mono();
        if (http_fd < 0 && t >= http_next_bind) http_bind();
        if (!setup) {
            if (t >= next_ntp) ntp_sync();
            mqtt_tick();
        }
        fd_set r; FD_ZERO(&r); int mx = -1;
        if (http_fd >= 0) { FD_SET(http_fd, &r); mx = http_fd; }
        if (mqtt_fd >= 0) { FD_SET(mqtt_fd, &r); if (mqtt_fd > mx) mx = mqtt_fd; }
        struct timeval tv = { 0, 200000 };
        int n = select(mx + 1, &r, NULL, NULL, &tv);
        if (n > 0 && mqtt_fd >= 0 && FD_ISSET(mqtt_fd, &r)) mqtt_poll_rx();
        if (n > 0 && http_fd >= 0 && FD_ISSET(http_fd, &r)) {
            int c = accept(http_fd, NULL, NULL);
            if (c >= 0) { handle_http(c); shutdown(c, SHUT_WR); close(c); }
        }
        sensor_tick();
        if (reboot_at && mono() >= reboot_at) {
            if (mqtt_fd >= 0) mqtt_publish("status", "offline", 1);
            do_reboot();
        }
    }
}
