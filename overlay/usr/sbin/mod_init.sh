#!/bin/sh
# DCH-S150 Mod: Systemstart. Ersetzt den D-Link-"control_center" vollstaendig (letzte Zeile in /etc/rc.d/rcS).
# Vorher hat rcS bereits Dateisysteme, Geraetedateien und den Hardware-Watchdog (wd_keepalive) eingerichtet.
#
#  - WLAN konfiguriert  -> WLAN-Client auf ath1
#  - sonst / nach 2 Fehlversuchen -> Setup-WLAN "DCH-S150-xxxx" (offen), Weboberflaeche auf 192.168.0.60
#  - Notausgang: Datei /dch/mod/use_dlink anlegen -> beim naechsten Start laeuft wieder die D-Link-Software
trap '' HUP
M=/dch/mod
D=/usr/sbin/dchmqttd
FAILLOG=$M/wifi_fail.log
MODDIR=/lib/modules/2.6.31/net
BOOTLOG=$M/boot.log
log() {
  echo "$(date) $*" >> /tmp/mod_boot.log
  logger -t mod_init "$*" 2>/dev/null
  [ -d $M ] && echo "$(date) $*" >> $BOOTLOG
}
cfgval() { grep "^$1=" $M/config 2>/dev/null | head -n 1 | cut -d= -f2-; }
sta_ok() { ifconfig ath1 | grep -q "inet addr" && ! iwconfig ath1 | grep -q "Not-Associated"; }
mtdnum() { grep "\"$1\"" /proc/mtd | cut -d: -f1 | sed 's/mtd//'; }

syslogd -C
klogd
log "Start"
ifconfig lo 127.0.0.1 netmask 255.0.0.0 up

# Einstellungs-Partition (JFFS2 "mydlink") unter /dch einhaengen
N=$(mtdnum mydlink)
[ -b /dev/mtdblock$N ] || mknod /dev/mtdblock$N b 31 $N
mkdir -p /dch
mount -t jffs2 /dev/mtdblock$N /dch || log "FEHLER: /dch konnte nicht eingehaengt werden"
mkdir -p $M
# Startprotokoll klein halten (letzte ~4 KiB), Beginn eines neuen Starts markieren
if [ -f $BOOTLOG ] && [ $(wc -c < $BOOTLOG) -gt 8192 ]; then
  tail -c 4096 $BOOTLOG > /tmp/boot.log.tmp && cat /tmp/boot.log.tmp > $BOOTLOG; rm -f /tmp/boot.log.tmp
fi
echo "==== Start $(cat /version.mod 2>/dev/null)" >> $BOOTLOG

# Notausgang zur Original-Software
if [ -f $M/use_dlink ]; then
  log "use_dlink gesetzt: starte D-Link control_center"
  umount /dch
  exec control_center
fi

[ "$(cfgval telnet)" = 1 ] && /usr/sbin/telnetd -p 23 -l /bin/sh && log "Telnet aktiv"

# PIR-Sensor einschalten (Werkswerte von D-Link: Empfindlichkeit 50, Sperrzeit 20 s)
led() { for v in "$@"; do echo $v > /proc/led_gpio; done; }   # Werte siehe dchmqttd.c (0 und 8 nie verwenden)
led 2 5 1                    # orange: Geraet startet
echo 1 > /proc/pir_enable
echo 50 > /proc/pir_sensitivity
echo 20 > /proc/pir_backoff

# WLAN-Treiber laden
for m in asf adf ath_hal ath_rate_atheros ath_dev umac; do
  insmod $MODDIR/$m.ko || log "FEHLER: insmod $m"
done
i=0
while [ ! -d /sys/class/net/wifi0 ] && [ $i -lt 20 ]; do i=$((i+1)); sleep 1; done
[ -d /sys/class/net/wifi0 ] || log "FEHLER: wifi0 fehlt"

# Geraete-MAC aus der Werks-Partition "MP" (Klartext, z.B. "C4:12:F5:17:91:97"). Ohne sie haette das WLAN
# die Platzhalter-Adresse 00:03:7F:xx des Atheros-Treibers, und mehrere Sensoren haetten dieselbe MAC.
MPN=$(mtdnum MP)
[ -n "$MPN" ] && { [ -b /dev/mtdblock$MPN ] || mknod /dev/mtdblock$MPN b 31 $MPN; }
MAC=$(dd if=/dev/mtdblock$MPN bs=256 count=1 2>/dev/null | tr -c '0-9A-Fa-f:' '\n' |
      sed -n 's/^.*\([0-9A-Fa-f][0-9A-Fa-f]\(:[0-9A-Fa-f][0-9A-Fa-f]\)\{5\}\)$/\1/p' | head -n 1)
case "$MAC" in
  ""|00:00:00:00:00:00|FF:FF:FF:FF:FF:FF|ff:ff:ff:ff:ff:ff)
    log "WARNUNG: keine MAC in der MP-Partition gefunden"
    MAC=$(cat /sys/class/net/wifi0/address 2>/dev/null) ;;
  *)
    iwpriv wifi0 setHwaddr $MAC 2>/dev/null || log "WARNUNG: setHwaddr fehlgeschlagen"
    ifconfig wifi0 hw ether $MAC 2>/dev/null ;;
esac
SUFFIX=$(echo $MAC | tr -d ':' | tr 'abcdef' 'ABCDEF' | cut -c9-12)
log "MAC $MAC (wifi0 meldet $(cat /sys/class/net/wifi0/address 2>/dev/null))"

# Hostname (Standard: dch-s150-<letzte 4 Stellen der MAC>)
HN=$(cfgval hostname)
[ -z "$HN" ] && HN="dch-s150-$(echo $SUFFIX | tr 'ABCDEF' 'abcdef')"
hostname "$HN"

# Modus festlegen
FAIL=$(cat $M/failcount 2>/dev/null)
[ -z "$FAIL" ] && FAIL=0
if [ -f $M/sta.conf ] && [ "$FAIL" -lt 2 ]; then MODE=sta; else MODE=setup; fi
echo $MODE > /tmp/dch_mode
log "Modus $MODE (Fehlversuche bisher: $FAIL), Hostname $HN"

# Daemon mit Neustart-Schleife. Wiederholte Abstuerze landen nur im RAM-Protokoll (Flash schonen); nach drei
# schnellen Abstuerzen hintereinander laeuft er ohne LED-Steuerung weiter, damit die Weboberflaeche erreichbar bleibt.
start_daemon() {
  (
    n=0
    while true; do
      t0=$(date +%s); $D; rc=$?; t1=$(date +%s)
      if [ $((t1 - t0)) -ge 0 ] && [ $((t1 - t0)) -lt 30 ]; then n=$((n+1)); else n=0; fi
      echo "$(date) dchmqttd beendet (Exitcode $rc, schnelle Abstuerze: $n)" >> /tmp/mod_boot.log
      if [ $n -eq 1 ]; then log "dchmqttd beendet (Exitcode $rc)"; fi
      if [ $n -eq 3 ] && [ -z "$DCH_LED" ]; then
        export DCH_LED=/dev/null
        log "dchmqttd stuerzt wiederholt ab - LED-Steuerung deaktiviert"
      fi
      if [ $n -gt 5 ]; then sleep 60; else sleep 5; fi
    done
  ) &
}

if [ $MODE = sta ]; then
  wlanconfig ath1 create wlandev wifi0 wlanmode sta nosbeacon >/dev/null
  ifconfig ath1 hw ether $MAC 2>/dev/null
  iwpriv ath1 shortgi 1 2>/dev/null
  ifconfig ath1 up
  log "ath1 MAC $(cat /sys/class/net/ath1/address 2>/dev/null)"
  : > /tmp/wpa.log
  wpa_supplicant -c$M/sta.conf -iath1 >> /tmp/wpa.log 2>&1 &
  udhcpc -i ath1 -s /usr/sbin/mod_dhcp.sh -x hostname:$HN -t 10 -T 3 -A 10 -b -p /var/run/udhcpc_sta.pid
  start_daemon

  i=0
  while ! sta_ok; do
    i=$((i+1))
    if [ $i -gt 90 ]; then
      FAIL=$((FAIL+1)); echo $FAIL > $M/failcount
      {
        echo "$(date) Fehlversuch $FAIL: keine Verbindung nach 90 Sekunden"
        echo "--- iwconfig"; iwconfig ath1 2>&1
        echo "--- Sichtbare Netze"; iwlist ath1 scan 2>&1 | grep -e ESSID -e Channel: -e Quality | head -n 30
        echo "--- wpa_supplicant"; tail -n 25 /tmp/wpa.log
      } > $FAILLOG 2>&1
      sync
      log "Keine WLAN-Verbindung, Fehlversuch $FAIL, Neustart"
      sleep 2; reboot; exit 0
    fi
    sleep 1
  done
  [ "$FAIL" != 0 ] && echo 0 > $M/failcount
  rm -f $FAILLOG; sync
  log "Verbunden: $(ifconfig ath1 | grep 'inet addr')"

  # Verbindung ueberwachen: 5 Minuten ohne WLAN -> Neustart
  bad=0
  while sleep 30; do
    if sta_ok; then bad=0; else bad=$((bad+1)); log "WLAN-Verbindung gestoert ($bad/10)"; fi
    [ $(wc -c < /tmp/wpa.log) -gt 65536 ] && : > /tmp/wpa.log
    if [ $bad -ge 10 ]; then log "WLAN seit 5 Minuten weg, Neustart"; sync; reboot; exit 0; fi
  done
else
  # Setup-WLAN: offener Access Point wie bei D-Link, Bridge br0 mit 192.168.0.60, DHCP fuer Clients
  wlanconfig ath0 create wlandev wifi0 wlanmode ap >/dev/null
  ifconfig ath0 hw ether $MAC 2>/dev/null
  iwpriv ath0 mode 11NGHT20 2>/dev/null
  iwconfig ath0 channel 6 2>/dev/null
  brctl addbr br0
  brctl setfd br0 0
  ifconfig ath0 up
  brctl addif br0 ath0
  ifconfig br0 192.168.0.60 netmask 255.255.255.0 up
  cat > /var/etc/mod_ap.conf <<CONF
interface=ath0
bridge=br0
driver=atheros
logger_syslog=-1
logger_syslog_level=2
ctrl_interface=/var/run/hostapd
ctrl_interface_group=0
ssid=DCH-S150-$SUFFIX
dtim_period=1
max_num_sta=8
macaddr_acl=0
ignore_broadcast_ssid=0
wme_enabled=0
auth_algs=1
wps_state=0
CONF
  hostapd -B /var/etc/mod_ap.conf || {
    # aeltere hostapd-Versionen kennen "driver=atheros" ggf. nicht
    sed -i '/^driver=/d' /var/etc/mod_ap.conf; hostapd -B /var/etc/mod_ap.conf; }
  cat > /var/etc/mod_udhcpd.conf <<CONF
interface br0
start 192.168.0.80
end 192.168.0.99
max_leases 20
lease_file /var/run/udhcpd.leases
pidfile /var/run/udhcpd.pid
option subnet 255.255.255.0
option router 192.168.0.60
option dns 192.168.0.60
option lease 600
CONF
  touch /var/run/udhcpd.leases
  udhcpd /var/etc/mod_udhcpd.conf || log "FEHLER: udhcpd startet nicht"
  sleep 1
  ps | grep -q "[u]dhcpd" || log "FEHLER: udhcpd laeuft nicht"
  led 2 7                    # orange blinkend: Setup-WLAN
  log "Setup-WLAN DCH-S150-$SUFFIX aktiv, ath0 MAC $(cat /sys/class/net/ath0/address 2>/dev/null)"
  start_daemon
  if [ -f $M/sta.conf ]; then
    # WLAN ist eingetragen, war aber nicht erreichbar: naechster Neustart versucht es wieder.
    echo 0 > $M/failcount; sync
    sleep 600
    [ -f /tmp/ui_active ] || { log "Setup-Zeit abgelaufen, neuer WLAN-Versuch"; reboot; }
  fi
fi
