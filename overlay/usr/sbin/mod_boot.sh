#!/bin/sh
# DCH-S150 Mod: Startablauf (wird am Ende von /etc/rc.d/rcS gestartet)
#  - WLAN konfiguriert  -> Client-Modus, D-Link-Setup-WLAN aus
#  - sonst / nach 2 Fehlversuchen -> Setup-WLAN "DCH-S150-xxxx", Weboberflaeche auf 192.168.0.60
trap '' HUP
M=/dch/mod
D=/usr/sbin/dchmqttd
log() { echo "$(date) $*" >> /tmp/mod_boot.log; logger -t mod_boot "$*" 2>/dev/null; }

log "Start"
# warten, bis control_center die JFFS2-Partition unter /dch eingehaengt hat
i=0
while ! grep -q " /dch " /proc/mounts; do
  i=$((i+1)); [ $i -gt 60 ] && break; sleep 1
done
mkdir -p $M

if grep -q "^telnet=1" $M/config 2>/dev/null; then
  /usr/sbin/telnetd -p 23 -l /bin/sh && log "Telnet aktiv"
fi

# D-Link-Stack WLAN/AP aufbauen lassen
sleep 40

# Nicht benoetigte D-Link-Dienste beenden (Cloud, HNAP-Webserver, Watchdog-Cronjobs)
killall crond app_center dchc_center avahi-daemon 2>/dev/null
sleep 1
killall lighttpd 2>/dev/null
sleep 1
killall -9 lighttpd 2>/dev/null

start_daemon() {
  ( while true; do $D; log "dchmqttd beendet, Neustart in 5s"; sleep 5; done ) &
}

FAIL=$(cat $M/failcount 2>/dev/null)
[ -z "$FAIL" ] && FAIL=0

if [ -f $M/sta.conf ] && [ "$FAIL" -lt 2 ]; then
  log "WLAN-Client-Modus (Fehlversuche bisher: $FAIL)"
  echo sta > /tmp/dch_mode
  killall wifi_center hostapd 2>/dev/null
  sleep 2
  ifconfig ath0 down 2>/dev/null
  brctl delif br0 ath0 2>/dev/null
  brctl delif br0 ath1 2>/dev/null
  if ! ifconfig ath1 >/dev/null 2>&1; then
    wlanconfig ath1 create wlandev wifi0 wlanmode sta nosbeacon
  fi
  ifconfig ath1 up
  wpa_supplicant -B -c$M/sta.conf -iath1 -P/var/run/wpa_sta.pid
  udhcpc -i ath1 -s /usr/sbin/mod_dhcp.sh -t 10 -T 3 -A 10 -b -p /var/run/udhcpc_sta.pid

  i=0
  while ! ifconfig ath1 | grep -q "inet addr"; do
    i=$((i+1))
    if [ $i -gt 90 ]; then
      FAIL=$((FAIL+1)); echo $FAIL > $M/failcount; sync
      log "Keine WLAN-Verbindung, Fehlversuch $FAIL, Neustart"
      sleep 2; reboot; exit 0
    fi
    sleep 1
  done
  [ "$FAIL" != 0 ] && { echo 0 > $M/failcount; sync; }
  log "Verbunden: $(ifconfig ath1 | grep 'inet addr')"
  start_daemon

  # Verbindung ueberwachen: 5 Minuten ohne WLAN -> Neustart
  bad=0
  while sleep 30; do
    if ifconfig ath1 | grep -q "inet addr" && ! iwconfig ath1 | grep -q "Not-Associated"; then
      bad=0
    else
      bad=$((bad+1)); log "WLAN-Verbindung gestoert ($bad/10)"
    fi
    if [ $bad -ge 10 ]; then log "WLAN seit 5 Minuten weg, Neustart"; sync; reboot; exit 0; fi
  done
else
  log "Setup-Modus"
  echo setup > /tmp/dch_mode
  start_daemon
  if [ -f $M/sta.conf ]; then
    # WLAN ist eingetragen, war aber nicht erreichbar: naechster Neustart versucht es wieder.
    echo 0 > $M/failcount; sync
    # Nach 10 Minuten ohne Anmeldung an der Weboberflaeche neu starten und WLAN erneut versuchen
    sleep 600
    [ -f /tmp/ui_active ] || { log "Setup-Zeit abgelaufen, neuer WLAN-Versuch"; reboot; }
  fi
fi
