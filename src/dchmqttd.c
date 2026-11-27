/*
 * dchmqttd - Custom-Daemon fuer den D-Link DCH-S150
 *
 *  - erkennt Bewegung ueber den Interrupt-Zaehler "PIR Motion Detection" in /proc/interrupts
 *  - publiziert per MQTT 3.1.1:  <base>/motion  ON|OFF   (retained)
 *                                <base>/state   JSON     (retained)
 *                                <base>/status  online|offline (retained, Last Will)
 *  - stellt die Uhr per SNTP
 *  - Webserver: passwortgeschuetzte Konfigurationsseite + REST (/api/status, /api/motion)
 *  - Reset-Knopf (Interrupt "Reset Factory Default"): alle Einstellungen loeschen, Neustart
 *  - Firmware-Update ueber die Weboberflaeche (/upload pruefen, /flash schreiben)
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
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <mtd/mtd-user.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netdb.h>

#ifndef VERSION
#define VERSION "1.6.2"
#endif

/* ------------------------------------------------------------------ Pfade */
static const char *P_CFG, *P_IRQ, *P_STACONF, *P_MODE, *P_PIRSENS, *P_ACTIVE, *P_LED;
static const char *P_FAILLOG, *P_FAILCOUNT, *P_MTDK, *P_MTDR, *P_FWTMP;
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
    char ntp_server[128], ui_pass[80], hostname[40];
    int mqtt_port, off_delay, pir_sens, api_public, telnet, pass_changed, led_off, led_motion;
} cfg_t;
static cfg_t cfg;

static void cfg_defaults(cfg_t *c, const char *mac4) {
    memset(c, 0, sizeof *c);
    c->mqtt_port = 1883; c->off_delay = 30; c->pir_sens = 50;
    snprintf(c->mqtt_topic, sizeof c->mqtt_topic, "dch-s150/%s", mac4);
    strcpy(c->ntp_server, "pool.ntp.org");
    strcpy(c->ui_pass, "admin");
    snprintf(c->hostname, sizeof c->hostname, "dch-s150-%s", mac4);
    for (char *p = c->hostname; *p; p++) *p = tolower((unsigned char)*p);
}

#define CFG_STR(n) { #n, c->n, sizeof c->n, NULL }
#define CFG_INT(n) { #n, NULL, 0, &c->n }
struct cfgkey { const char *k; char *s; size_t sz; int *i; };

static int cfg_keys(cfg_t *c, struct cfgkey *out) {
    struct cfgkey t[] = {
        CFG_STR(wifi_ssid), CFG_STR(wifi_psk), CFG_STR(mqtt_host), CFG_STR(mqtt_user),
        CFG_STR(mqtt_pass), CFG_STR(mqtt_topic), CFG_STR(ntp_server), CFG_STR(ui_pass), CFG_STR(hostname),
        CFG_INT(mqtt_port), CFG_INT(off_delay), CFG_INT(pir_sens), CFG_INT(api_public),
        CFG_INT(telnet), CFG_INT(pass_changed), CFG_INT(led_off), CFG_INT(led_motion),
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
    if (c->pir_sens < 1 || c->pir_sens > 100) c->pir_sens = 50;   /* alte Configs: 0 hiess "Werkswert" */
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
static double next_ntp, reboot_at;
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
    o += snprintf(b + o, sz - o, ",\"ip\":\"%s\",\"hostname\":\"%s\"", ip, cfg.hostname);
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
/* Schreibt einen Wert in eine /proc-Datei der D-Link-Treiber - bewusst mit einem einzigen write() statt stdio:
   musl schreibt beim fclose per writev() mit einem leeren zweiten Puffer, und der LED-Treiber stuerzt bei einem
   Schreibzugriff der Laenge 0 im Kernel ab (NULL-Zeiger). Das hat dchmqttd in 1.5.0-1.6.0 abstuerzen lassen. */
static int proc_write(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);   /* O_CREAT/O_TRUNC nur fuer Testdateien */
    if (fd < 0) return -1;
    size_t n = strlen(val);
    int rc = write(fd, val, n) == (ssize_t)n ? 0 : -1;
    close(fd);
    return rc;
}

static void apply_pir_sens(void) {
    char v[16]; snprintf(v, sizeof v, "%d\n", cfg.pir_sens);
    if (!proc_write(P_PIRSENS, v)) logm("PIR-Empfindlichkeit auf %d gesetzt", cfg.pir_sens);
}

/* ------------------------------------------------------------------- LED */
/* /proc/led_gpio schaltet Farben der zweifarbigen LED zu, statt einen festen Zustand zu setzen (am Geraet ermittelt):
   2 = aus und Blinken stoppen, 1 = gruen an, 5 = rot an (5+1 = orange), 3/6/7 = gruen/rot/orange blinkend.
   0 verhaelt sich unvorhersehbar, 8 ist ein Testlauf, nach dem die LED haengt -> beide nie verwenden.
   Jeder Zustand wird daher als Folge geschrieben, beginnend mit 2. */
enum { LED_OFF, LED_GREEN, LED_RED, LED_ORANGE, LED_GREEN_BLINK, LED_RED_BLINK, LED_ORANGE_BLINK };
static const char *const LED_SEQ[] = { "2", "21", "25", "251", "23", "26", "27" };
static int led_cur = -1;
static void led_set(int st) {
    if (st == led_cur || st < 0 || st > LED_ORANGE_BLINK) return;
    for (const char *p = LED_SEQ[st]; *p; p++) {
        char v[3] = { *p, '\n', 0 };
        if (proc_write(P_LED, v)) return;
    }
    led_cur = st;
}
/* Setup-WLAN: orange blinkend. Client: orange beim Verbinden, rot ohne WLAN, rot blinkend ohne MQTT,
   im Normalbetrieb gruen (oder aus, falls eingestellt). Optional bei jeder Bewegung 1 s orange. */
static double led_flash_until;
static void led_tick(void) {
    if (!strcmp(mode, "setup")) { led_set(LED_ORANGE_BLINK); return; }
    if (mono() < led_flash_until) { led_set(LED_ORANGE); return; }
    char ip[32]; get_ip(ip, sizeof ip);
    if (!ip[0]) { led_set(uptime_s() < 150 ? LED_ORANGE : LED_RED); return; }
    if (cfg.mqtt_host[0] && mqtt_fd < 0) { led_set(LED_RED_BLINK); return; }
    led_set(cfg.led_off ? LED_OFF : LED_GREEN);
}

/* Reset-Knopf: sofort alle Mod-Einstellungen loeschen (WLAN, MQTT, Passwort, Hostname ...) und neu starten.
   Ohne Verzoegerung, weil die D-Link-Software auf den Knopf ebenfalls mit einem Neustart reagiert. */
static void factory_reset(void) {
    logm("Reset-Knopf: alle Einstellungen werden geloescht");
    led_set(LED_GREEN_BLINK);
    unlink(P_CFG); unlink(P_STACONF); unlink(P_FAILLOG); unlink(P_FAILCOUNT);
    sync();
    if (mqtt_fd >= 0) mqtt_publish("status", "offline", 1);
    do_reboot();
}

static void sensor_tick(void) {
    long long c;
    if (!read_irq("PIR Motion Detection", &c)) {
        if (irq_pir >= 0 && c != irq_pir) {
            last_motion_mono = mono();
            if (cfg.led_motion) { led_flash_until = mono() + 1.0; led_tick(); }
            if (!motion) { motion = 1; logm("Bewegung erkannt"); publish_state(); }
        }
        irq_pir = c;
    }
    int off = cfg.off_delay < 1 ? 1 : cfg.off_delay;
    if (motion && mono() - last_motion_mono >= off) { motion = 0; logm("Keine Bewegung mehr"); publish_state(); }

    if (!read_irq("Reset Factory Default", &c)) {
        if (irq_reset >= 0 && c != irq_reset) factory_reset();
        irq_reset = c;
    }
}

/* -------------------------------------------------------- Firmware-Update */
#define FW_HDR 0x48
#define FW_ROOTFS_OFS 0xE0000
#define FW_PART_MAX 0x4D0000      /* uImage (mtd7, 0xE0000) + rootfs (mtd8, 0x3F0000) */
#define FW_ROOTFS_MAX 0x3F0000
#define FW_UPLOAD_MAX (6 * 1024 * 1024)

static unsigned char *fw_buf;
static size_t fw_len;
static char fw_ver[20], fw_modv[32];
static double flash_at;

static unsigned long be32(const unsigned char *p) { return ((unsigned long)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

/* Prueft ein DCH-S150-Image (Original oder Mod). NULL = ok, sonst Fehlertext. */
static const char *fw_check(const unsigned char *d, size_t len, char *ver, size_t vsz) {
    static const char sig[] = "HONEYBEE-FIRMWARE-DCH-S150";
    if (len < FW_HDR + 64) return "Datei zu klein";
    if (memcmp(d + 0x10, sig, sizeof sig - 1) || d[0x10 + sizeof sig - 1]) return "kein DCH-S150-Firmware-Image";
    unsigned long hl = d[0] | (d[1] << 8) | (d[2] << 16) | ((unsigned long)d[3] << 24);
    unsigned long ck = be32(d + 4), plen = be32(d + 8), rofs = be32(d + 12);
    if (hl != FW_HDR || plen != len - FW_HDR) return "Header-Laengen stimmen nicht (Datei unvollstaendig?)";
    if (rofs != FW_ROOTFS_OFS) return "unerwartete Partitionsaufteilung";
    if (plen > FW_PART_MAX || plen - rofs > FW_ROOTFS_MAX) return "Image zu gross fuer die Flash-Partitionen";
    unsigned long sum = 0; for (size_t i = FW_HDR; i < len; i++) sum += d[i];
    if ((sum & 0xffffffffUL) != ck) return "Pruefsumme falsch";
    const unsigned char *pl = d + FW_HDR;
    if (be32(pl) != 0x27051956UL) return "kein gueltiger Kernel (uImage) im Image";
    if (memcmp(pl + rofs, "hsqs", 4)) return "kein gueltiges Root-Dateisystem (SquashFS) im Image";
    if (ver) { size_t j = 0; for (int i = 0; i < 16 && d[0x30 + i] && j + 1 < vsz; i++) if (isprint(d[0x30 + i])) ver[j++] = d[0x30 + i]; ver[j] = 0; }
    return NULL;
}

/* Mod-Version aus der Markierung "DCHMOD:<version>" direkt hinter dem SquashFS (leer = Original von D-Link).
   Nur nach erfolgreichem fw_check() aufrufen. */
static void fw_modver(const unsigned char *d, size_t len, char *out, size_t sz) {
    out[0] = 0;
    const unsigned char *r = d + FW_HDR + FW_ROOTFS_OFS;
    size_t rl = len - FW_HDR - FW_ROOTFS_OFS;
    if (rl < 48) return;
    unsigned long long used = 0;
    for (int i = 7; i >= 0; i--) used = (used << 8) | r[40 + i];
    if (used + 8 > rl || memcmp(r + used, "DCHMOD:", 7)) return;
    size_t j = 0;
    for (size_t i = used + 7; i < rl && r[i] && j + 1 < sz && j < 24; i++) if (isprint(r[i])) out[j++] = r[i];
    out[j] = 0;
}

/* Sucht eine MTD-Partition anhand ihres Namens in /proc/mtd und prueft die Groesse.
   Ergebnis "/dev/mtdN" in out; -1, wenn nicht gefunden oder Groesse unerwartet. */
static int mtd_find(const char *name, unsigned long size, char *out, size_t sz) {
    FILE *f = fopen("/proc/mtd", "r");
    if (!f) return -1;
    char line[128], want[64]; int rc = -1;
    snprintf(want, sizeof want, "\"%s\"", name);
    while (fgets(line, sizeof line, f)) {
        int n; unsigned long psz, es; char nm[64];
        if (sscanf(line, "mtd%d: %lx %lx %63s", &n, &psz, &es, nm) == 4 && !strcmp(nm, want)) {
            if (psz == size) { snprintf(out, sz, "/dev/mtd%d", n); rc = 0; }
            else logm("Flash: Partition %s hat unerwartete Groesse %#lx", name, psz);
            break;
        }
    }
    fclose(f);
    return rc;
}

/* Oeffnet eine MTD-Partition; legt den Geraeteknoten bei Bedarf in /tmp an. */
static int mtd_open(const char *dev) {
    int fd = open(dev, O_RDWR | O_SYNC);
    if (fd >= 0 || strncmp(dev, "/dev/mtd", 8)) return fd;
    int n = atoi(dev + 8);
    char alt[32]; snprintf(alt, sizeof alt, "/tmp/mtd%d", n);
    unlink(alt);
    if (mknod(alt, S_IFCHR | 0600, makedev(90, 2 * n))) return -1;
    return open(alt, O_RDWR | O_SYNC);
}

/* Schreibt data auf eine MTD-Partition (loeschen, schreiben, zuruecklesen). Testmodus: normale Datei. */
static int mtd_write(const char *dev, const unsigned char *data, size_t len) {
    int fd = mtd_open(dev);
    if (fd < 0) { logm("Flash: %s nicht zu oeffnen: %s", dev, strerror(errno)); return -1; }
    struct stat st; fstat(fd, &st);
    size_t es = 0x10000, total = len;
    if (S_ISCHR(st.st_mode)) {
        struct mtd_info_user mi;
        if (ioctl(fd, MEMGETINFO, &mi)) { logm("Flash: MEMGETINFO %s fehlgeschlagen", dev); close(fd); return -1; }
        if (len > mi.size) { logm("Flash: Daten groesser als %s", dev); close(fd); return -1; }
        es = mi.erasesize ? mi.erasesize : 0x10000;
        total = (len + es - 1) / es * es;
        for (size_t o = 0; o < total; o += es) {
            struct erase_info_user ei = { (unsigned)o, (unsigned)es };
            if (ioctl(fd, MEMERASE, &ei)) { logm("Flash: Loeschen bei %#zx fehlgeschlagen", o); close(fd); return -1; }
        }
    } else if (ftruncate(fd, 0)) { close(fd); return -1; }
    unsigned char *blk = malloc(es), *rb = malloc(es);
    int ok = blk && rb;
    lseek(fd, 0, SEEK_SET);
    for (size_t o = 0; ok && o < total; o += es) {
        size_t n = len > o ? (len - o < es ? len - o : es) : 0;
        memset(blk, 0xff, es); if (n) memcpy(blk, data + o, n);
        if (write(fd, blk, es) != (ssize_t)es) { logm("Flash: Schreibfehler bei %#zx", o); ok = 0; }
    }
    lseek(fd, 0, SEEK_SET);
    for (size_t o = 0; ok && o < len; o += es) {
        size_t n = len - o < es ? len - o : es;
        if (read(fd, rb, n) != (ssize_t)n || memcmp(rb, data + o, n)) { logm("Flash: Pruefung bei %#zx fehlgeschlagen", o); ok = 0; }
    }
    free(blk); free(rb); close(fd);
    return ok ? 0 : -1;
}

/* Eigenstaendiger Flash-Modus: laeuft als Kopie aus /tmp (RAM), damit nichts mehr aus dem Flash nachgeladen wird. */
static int flash_main(const char *path) {
    signal(SIGTERM, SIG_IGN); signal(SIGHUP, SIG_IGN); signal(SIGINT, SIG_IGN);
    led_set(LED_GREEN_BLINK);
    FILE *f = fopen(path, "rb");
    if (!f) { logm("Flash: %s fehlt", path); return 1; }
    fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *d = malloc(len);
    if (!d || fread(d, 1, len, f) != (size_t)len) { logm("Flash: Lesefehler"); return 1; }
    fclose(f);
    char ver[20];
    const char *err = fw_check(d, len, ver, sizeof ver);
    if (err) { logm("Flash abgebrochen: %s", err); return 1; }
    char mv[32]; fw_modver(d, len, mv, sizeof mv);
    if (mv[0]) snprintf(ver, sizeof ver, "Mod %s", mv);
    const unsigned char *pl = d + FW_HDR;
    size_t plen = len - FW_HDR;
    /* Partitionen per Name bestimmen (Testumgebung: DCH_MTD_KERNEL/DCH_MTD_ROOTFS gesetzt) */
    char devk[32], devr[32];
    if (getenv("DCH_MTD_KERNEL") || getenv("DCH_MTD_ROOTFS")) {
        snprintf(devk, sizeof devk, "%s", P_MTDK); snprintf(devr, sizeof devr, "%s", P_MTDR);
    } else if (mtd_find("uImage", FW_ROOTFS_OFS, devk, sizeof devk) || mtd_find("rootfs", FW_ROOTFS_MAX, devr, sizeof devr)) {
        logm("Flash abgebrochen: Partitionen uImage/rootfs nicht wie erwartet - es wurde nichts geschrieben");
        return 1;
    }
    logm("Flash: schreibe Firmware %s (Root-FS %s, dann Kernel %s) - nicht vom Strom trennen!", ver, devr, devk);
    int rc = -1;
    for (int attempt = 0; attempt < 2 && rc; attempt++)
        rc = mtd_write(devr, pl + FW_ROOTFS_OFS, plen - FW_ROOTFS_OFS);
    if (!rc) { rc = -1; for (int attempt = 0; attempt < 2 && rc; attempt++) rc = mtd_write(devk, pl, FW_ROOTFS_OFS); }
    logm(rc ? "Flash FEHLGESCHLAGEN - ggf. Recovery-Modus verwenden" : "Flash erfolgreich, Neustart");
    sync(); sleep(2);
    if (NOREBOOT) { logm("(NOREBOOT gesetzt, kein echter Neustart)"); return rc ? 1 : 0; }
    reboot(RB_AUTOBOOT);
    return 0;
}

static void start_flash(void) {
    logm("Firmware-Update %s%s wird vorbereitet", fw_modv[0] ? "Mod " : "D-Link ", fw_modv[0] ? fw_modv : fw_ver);
    if (mqtt_fd >= 0) { mqtt_publish("status", "offline", 1); close(mqtt_fd); mqtt_fd = -1; }
    if (http_fd >= 0) { close(http_fd); http_fd = -1; }
    led_set(LED_GREEN_BLINK);
    FILE *f = fopen(P_FWTMP, "wb");
    if (!f || fwrite(fw_buf, 1, fw_len, f) != fw_len) { logm("Firmware-Update: /tmp voll?"); if (f) fclose(f); flash_at = 0; return; }
    fclose(f);
    free(fw_buf); fw_buf = NULL;
    /* eigene Programmdatei nach /tmp kopieren und von dort im Flash-Modus starten */
    const char *self = "/tmp/dchflash";
    int in = open("/proc/self/exe", O_RDONLY), out = open(self, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    char buf[8192]; ssize_t n; int ok = in >= 0 && out >= 0;
    while (ok && (n = read(in, buf, sizeof buf)) > 0) if (write(out, buf, n) != n) ok = 0;
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    if (ok) execl(self, "dchflash", "--flash", P_FWTMP, (char *)NULL);
    logm("Firmware-Update: Start aus /tmp nicht moeglich, flashe direkt");
    exit(flash_main(P_FWTMP));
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
/* JSON-String inklusive Anfuehrungszeichen; Steuerzeichen werden maskiert */
static void sb_json(sbuf *s, const char *t) {
    sb(s, "\"");
    for (; t && *t; t++) {
        unsigned char c = (unsigned char)*t;
        if (c == '"' || c == '\\') sb(s, "\\%c", c);
        else if (c == '\n') sb(s, "\\n");
        else if (c < 0x20) sb(s, "\\u%04x", c);
        else sb(s, "%c", c);
    }
    sb(s, "\"");
}

static void http_send(int fd, const char *status, const char *ctype, const char *extra, const char *body) {
    char h[512]; size_t bl = strlen(body);
    int n = snprintf(h, sizeof h, "HTTP/1.0 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n%s\r\n",
                     status, ctype, bl, extra ? extra : "");
    send(fd, h, n, MSG_NOSIGNAL);
    for (size_t o = 0; o < bl;) { ssize_t w = send(fd, body + o, bl - o, MSG_NOSIGNAL); if (w <= 0) break; o += w; }
}
static void json_send(int fd, const char *body) { http_send(fd, "200 OK", "application/json; charset=utf-8", NULL, body); }
static void json_ok(int fd) { json_send(fd, "{\"ok\":true}\n"); }
static void json_err(int fd, const char *msg) {
    char b[512]; sbuf s = { b, 0, sizeof b };
    sb(&s, "{\"ok\":false,\"error\":"); sb_json(&s, msg); sb(&s, "}\n");
    json_send(fd, b);
}

/* Weboberflaeche (src/ui.html, beim Bauen als C-Array eingebettet) */
#include "ui_html.h"

static void api_config(int fd) {
    static char b[8192]; sbuf s = { b, 0, sizeof b };
    sb(&s, "{\"ok\":true,\"mode\":"); sb_json(&s, mode);
    sb(&s, ",\"wifi_ssid\":"); sb_json(&s, cfg.wifi_ssid);
    sb(&s, ",\"has_wifi_psk\":%s", cfg.wifi_psk[0] ? "true" : "false");
    sb(&s, ",\"mqtt_host\":"); sb_json(&s, cfg.mqtt_host);
    sb(&s, ",\"mqtt_port\":%d,\"mqtt_user\":", cfg.mqtt_port); sb_json(&s, cfg.mqtt_user);
    sb(&s, ",\"has_mqtt_pass\":%s,\"mqtt_topic\":", cfg.mqtt_pass[0] ? "true" : "false"); sb_json(&s, cfg.mqtt_topic);
    sb(&s, ",\"off_delay\":%d,\"pir_sens\":%d,\"ntp_server\":", cfg.off_delay, cfg.pir_sens); sb_json(&s, cfg.ntp_server);
    sb(&s, ",\"hostname\":"); sb_json(&s, cfg.hostname);
    sb(&s, ",\"api_public\":%s,\"telnet\":%s,\"led_off\":%s,\"led_motion\":%s", cfg.api_public ? "true" : "false",
       cfg.telnet ? "true" : "false", cfg.led_off ? "true" : "false", cfg.led_motion ? "true" : "false");
    char lb[3072] = ""; FILE *fl = fopen(P_FAILLOG, "r");
    if (fl) { size_t n = fread(lb, 1, sizeof lb - 1, fl); lb[n] = 0; fclose(fl); }
    sb(&s, ",\"wifi_fail_log\":"); if (lb[0]) sb_json(&s, lb); else sb(&s, "null");
    sb(&s, "}\n");
    json_send(fd, b);
}

/* Feld nur uebernehmen, wenn es im Formular vorkommt (Teil-Updates per REST moeglich) */
static int fset(const char *body, const char *name, char *dst, size_t sz) {
    char v[256];
    if (!form_get(body, name, v, sizeof v)) return 0;
    snprintf(dst, sz, "%s", v); return 1;
}
static void fbool(const char *body, const char *name, int *dst) {
    char v[8];
    if (form_get(body, name, v, sizeof v)) *dst = v[0] && strcmp(v, "0") && strcmp(v, "false");
}

static void handle_save(int fd, const char *body) {
    cfg_t old = cfg; char v[256];
    fset(body, "wifi_ssid", cfg.wifi_ssid, sizeof cfg.wifi_ssid);
    if (form_get(body, "wifi_psk", v, sizeof v) && v[0]) snprintf(cfg.wifi_psk, sizeof cfg.wifi_psk, "%s", v);
    if (!cfg.wifi_ssid[0]) cfg.wifi_psk[0] = 0;
    size_t pl = strlen(cfg.wifi_psk);
    if (pl && (pl < 8 || pl > 64)) { cfg = old; json_err(fd, "Das WLAN-Passwort muss 8 bis 63 Zeichen lang sein."); return; }
    fset(body, "mqtt_host", cfg.mqtt_host, sizeof cfg.mqtt_host);
    if (form_get(body, "mqtt_port", v, sizeof v)) { int p = atoi(v); cfg.mqtt_port = p > 0 && p < 65536 ? p : 1883; }
    fset(body, "mqtt_user", cfg.mqtt_user, sizeof cfg.mqtt_user);
    if (form_get(body, "mqtt_pass", v, sizeof v) && v[0]) snprintf(cfg.mqtt_pass, sizeof cfg.mqtt_pass, "%s", v);
    if (form_get(body, "mqtt_pass_clear", v, sizeof v) && strcmp(v, "0")) cfg.mqtt_pass[0] = 0;
    fset(body, "mqtt_topic", cfg.mqtt_topic, sizeof cfg.mqtt_topic);
    while (strlen(cfg.mqtt_topic) && cfg.mqtt_topic[strlen(cfg.mqtt_topic) - 1] == '/') cfg.mqtt_topic[strlen(cfg.mqtt_topic) - 1] = 0;
    if (!cfg.mqtt_topic[0]) snprintf(cfg.mqtt_topic, sizeof cfg.mqtt_topic, "dch-s150/%s", mac4);
    if (form_get(body, "off_delay", v, sizeof v)) { int d = atoi(v); cfg.off_delay = d < 1 ? 1 : d > 86400 ? 86400 : d; }
    if (form_get(body, "pir_sens", v, sizeof v)) { int d = atoi(v); cfg.pir_sens = d < 1 ? 50 : d > 100 ? 100 : d; }
    fset(body, "ntp_server", cfg.ntp_server, sizeof cfg.ntp_server);
    if (form_get(body, "hostname", v, sizeof v)) {
        size_t j = 0;
        for (size_t i = 0; v[i] && j + 1 < sizeof cfg.hostname && j < 32; i++) {
            char c = tolower((unsigned char)v[i]);
            if (isalnum((unsigned char)c) || (c == '-' && j)) cfg.hostname[j++] = c;
        }
        while (j && cfg.hostname[j - 1] == '-') j--;
        cfg.hostname[j] = 0;
        if (!j) { snprintf(cfg.hostname, sizeof cfg.hostname, "dch-s150-%s", mac4); for (char *p = cfg.hostname; *p; p++) *p = tolower((unsigned char)*p); }
    }
    fbool(body, "api_public", &cfg.api_public);
    fbool(body, "telnet", &cfg.telnet);
    fbool(body, "led_off", &cfg.led_off);
    fbool(body, "led_motion", &cfg.led_motion);

    if (cfg_save(&cfg)) { cfg = old; json_err(fd, "Die Einstellungen konnten nicht gespeichert werden."); return; }
    int wifi_changed = strcmp(old.wifi_ssid, cfg.wifi_ssid) || strcmp(old.wifi_psk, cfg.wifi_psk);
    if (wifi_changed) write_staconf(&cfg);
    int reboot = wifi_changed || old.telnet != cfg.telnet || strcmp(old.hostname, cfg.hostname);
    if (!reboot) {
        if (strcmp(old.mqtt_host, cfg.mqtt_host) || old.mqtt_port != cfg.mqtt_port || strcmp(old.mqtt_user, cfg.mqtt_user) ||
            strcmp(old.mqtt_pass, cfg.mqtt_pass) || strcmp(old.mqtt_topic, cfg.mqtt_topic)) {
            if (mqtt_fd >= 0) { mqtt_publish("status", "offline", 1); close(mqtt_fd); mqtt_fd = -1; }
            mqtt_backoff = 5; mqtt_next_try = 0;
        }
        if (old.pir_sens != cfg.pir_sens) apply_pir_sens();
        if (strcmp(old.ntp_server, cfg.ntp_server)) next_ntp = 0;
    } else reboot_at = mono() + 2;
    char r[128];
    snprintf(r, sizeof r, "{\"ok\":true,\"reboot\":%s,\"wifi_changed\":%s}\n", reboot ? "true" : "false", wifi_changed ? "true" : "false");
    json_send(fd, r);
}

static void handle_upload(int fd, const char *first, size_t have, size_t cl) {
    if (cl < FW_HDR || cl > FW_UPLOAD_MAX) { http_send(fd, "400 Bad Request", "application/json", NULL, "{\"ok\":false,\"error\":\"Dateigroesse ungueltig\"}\n"); return; }
    free(fw_buf); fw_buf = NULL; fw_len = 0;
    unsigned char *b = malloc(cl);
    if (!b) { http_send(fd, "500 Internal Server Error", "application/json", NULL, "{\"ok\":false,\"error\":\"zu wenig Speicher\"}\n"); return; }
    if (have > cl) have = cl;
    memcpy(b, first, have);
    struct timeval to = { 10, 0 }; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof to);
    while (have < cl) {
        ssize_t n = recv(fd, b + have, cl - have, 0);
        if (n <= 0) { free(b); logm("Upload abgebrochen"); return; }
        have += n;
    }
    char ver[20], resp[256];
    const char *err = fw_check(b, cl, ver, sizeof ver);
    if (err) {
        free(b);
        snprintf(resp, sizeof resp, "{\"ok\":false,\"error\":\"%s\"}\n", err);
        http_send(fd, "200 OK", "application/json", NULL, resp);
        logm("Firmware-Upload abgelehnt: %s", err);
        return;
    }
    fw_buf = b; fw_len = cl; snprintf(fw_ver, sizeof fw_ver, "%s", ver);
    fw_modver(b, cl, fw_modv, sizeof fw_modv);
    sbuf s = { resp, 0, sizeof resp };
    sb(&s, "{\"ok\":true,\"version\":"); sb_json(&s, ver);
    sb(&s, ",\"mod_version\":"); if (fw_modv[0]) sb_json(&s, fw_modv); else sb(&s, "null");
    /* bekannte Original-Images von D-Link (Pruefsumme im Header): 1.23B01, 1.22B06 */
    unsigned long ck = be32(b + 4);
    sb(&s, ",\"kind\":\"%s\"", fw_modv[0] ? "mod" : (ck == 0x20c5b1beUL || ck == 0x206fb2d7UL) ? "dlink" : "unknown");
    sb(&s, ",\"size\":%zu}\n", cl);
    http_send(fd, "200 OK", "application/json", NULL, resp);
    logm("Firmware-Upload ok: %s %s, %zu Bytes", fw_modv[0] ? "Mod" : "D-Link", fw_modv[0] ? fw_modv : ver, cl);
}

static void handle_http(int fd) {
    struct timeval to = { 3, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof to);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &to, sizeof to);
    static char req[12288]; size_t len = 0; char *hend = NULL;
    while (len < sizeof req - 1) {
        ssize_t n = recv(fd, req + len, sizeof req - 1 - len, 0);
        if (n <= 0) break;
        len += n; req[len] = 0;
        if ((hend = strstr(req, "\r\n\r\n"))) break;
    }
    if (!hend) return;
    size_t hlen = hend + 4 - req, have = len - hlen;
    char *cl_h = strcasestr(req, "\r\nContent-Length:");
    size_t cl = cl_h && cl_h < hend ? (size_t)atol(cl_h + 17) : 0;
    char method[8] = "", path[128] = "";
    sscanf(req, "%7s %127s", method, path);
    char *q = strchr(path, '?'); if (q) *q = 0;
    int post = !strcmp(method, "POST");

    /* Abmelden: 401 ohne WWW-Authenticate, damit der Browser seine gespeicherten Zugangsdaten verwirft */
    if (!strcmp(path, "/api/logout")) { http_send(fd, "401 Unauthorized", "application/json", NULL, "{\"ok\":true}\n"); return; }

    /* Authentifizierung (HTTP Basic, Benutzer admin) */
    int authed = 0;
    char *ah = strcasestr(req, "\r\nAuthorization: Basic ");
    if (ah && ah < hend) {
        char tok[256], dec[256]; sscanf(ah + 23, "%255s", tok); b64dec(tok, dec, sizeof dec);
        char want[128]; snprintf(want, sizeof want, "admin:%s", cfg.ui_pass);
        authed = !strcmp(dec, want);
    }
    int public_api = !strcmp(path, "/api/status") || !strcmp(path, "/api/motion");
    if (!authed && !(public_api && cfg.api_public && cfg.pass_changed)) {
        http_send(fd, "401 Unauthorized", "text/plain; charset=utf-8", "WWW-Authenticate: Basic realm=\"DCH-S150\"\r\n",
                  "Anmeldung erforderlich (Benutzer admin)\n");
        return;
    }
    if (authed && !public_api) { int t = open(P_ACTIVE, O_WRONLY | O_CREAT, 0600); if (t >= 0) close(t); }

    /* Firmware-Upload: grosser Body, wird gestreamt */
    if (post && (!strcmp(path, "/api/upload") || !strcmp(path, "/upload"))) {
        if (!cfg.pass_changed) { json_err(fd, "Bitte zuerst ein Passwort festlegen."); return; }
        handle_upload(fd, hend + 4, have, cl); return;
    }

    /* kleine Formulare: Rest des Bodys lesen (max. 4 KiB) */
    size_t want = cl > 4096 ? 4096 : cl;
    while (have < want && len < sizeof req - 1) {
        ssize_t n = recv(fd, req + len, sizeof req - 1 - len, 0);
        if (n <= 0) break;
        len += n; have += n;
    }
    req[len] = 0;
    *hend = 0; char *body = hend + 4;

    if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
        http_send(fd, "200 OK", "text/html; charset=utf-8", NULL, (const char *)APP_HTML); return;
    }
    if (!strcmp(path, "/api/status")) {
        char j[1024]; status_json(j, sizeof j, 1);
        size_t l = strlen(j); snprintf(j + l - 1, sizeof j - l + 1, ",\"pass_changed\":%s}\n", cfg.pass_changed ? "true" : "false");
        http_send(fd, "200 OK", "application/json", "Access-Control-Allow-Origin: *\r\n", j); return;
    }
    if (!strcmp(path, "/api/motion")) { http_send(fd, "200 OK", "text/plain", "Access-Control-Allow-Origin: *\r\n", motion ? "ON\n" : "OFF\n"); return; }

    if (post && !strcmp(path, "/api/password")) {
        char a[100], b[100]; form_get(body, "pw1", a, sizeof a); form_get(body, "pw2", b, sizeof b);
        const char *err = strlen(a) < 6 ? "Das Passwort muss mindestens 6 Zeichen lang sein." :
                          strcmp(a, b) ? "Die Passwoerter stimmen nicht ueberein." :
                          strchr(a, ':') ? "Ein Doppelpunkt ist im Passwort nicht erlaubt." : NULL;
        if (err) { json_err(fd, err); return; }
        snprintf(cfg.ui_pass, sizeof cfg.ui_pass, "%s", a); cfg.pass_changed = 1;
        if (cfg_save(&cfg)) { json_err(fd, "Das Passwort konnte nicht gespeichert werden."); return; }
        logm("Passwort der Weboberflaeche geaendert");
        json_ok(fd); return;
    }
    if (!cfg.pass_changed) {
        http_send(fd, "403 Forbidden", "application/json", NULL, "{\"ok\":false,\"error\":\"password_required\"}\n"); return;
    }
    if (!strcmp(path, "/api/config")) { if (post) handle_save(fd, body); else api_config(fd); return; }
    if (post && !strcmp(path, "/api/reboot")) { json_ok(fd); reboot_at = mono() + 2; return; }
    if (post && !strcmp(path, "/api/clearlog")) { unlink(P_FAILLOG); sync(); json_ok(fd); return; }
    if (post && !strcmp(path, "/api/flash")) {
        if (!fw_buf) { json_err(fd, "Bitte zuerst eine Firmware-Datei hochladen und pruefen lassen."); return; }
        json_ok(fd); flash_at = mono() + 1; return;
    }
    http_send(fd, "404 Not Found", "application/json", NULL, "{\"ok\":false,\"error\":\"not_found\"}\n");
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
    P_CFG = envor("DCH_CFG", "/dch/mod/config");
    P_STACONF = envor("DCH_STACONF", "/dch/mod/sta.conf");
    P_IRQ = envor("DCH_IRQ", "/proc/interrupts");
    P_MODE = envor("DCH_MODE", "/tmp/dch_mode");
    P_PIRSENS = envor("DCH_PIRSENS", "/proc/pir_sensitivity");
    P_LED = envor("DCH_LED", "/proc/led_gpio");
    P_ACTIVE = envor("DCH_ACTIVE", "/tmp/ui_active");
    P_FAILLOG = envor("DCH_FAILLOG", "/dch/mod/wifi_fail.log");
    P_FAILCOUNT = envor("DCH_FAILCOUNT", "/dch/mod/failcount");
    P_MTDK = envor("DCH_MTD_KERNEL", "/dev/mtd7");
    P_MTDR = envor("DCH_MTD_ROOTFS", "/dev/mtd8");
    P_FWTMP = envor("DCH_FWTMP", "/tmp/fw.bin");
    HTTP_PORT = atoi(envor("DCH_PORT", "80"));
    NOREBOOT = getenv("DCH_NOREBOOT") != NULL;
    use_syslog = getenv("DCH_STDERR") == NULL;
    if (use_syslog) openlog("dchmqttd", LOG_PID, LOG_DAEMON);
    signal(SIGPIPE, SIG_IGN);
    if (argc >= 3 && !strcmp(argv[1], "--flash")) return flash_main(argv[2]);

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
        static double next_led;
        if (mono() >= next_led) { led_tick(); next_led = mono() + 0.2; }
        if (flash_at && mono() >= flash_at) start_flash();
        if (reboot_at && mono() >= reboot_at) {
            if (mqtt_fd >= 0) mqtt_publish("status", "offline", 1);
            do_reboot();
        }
    }
}
