# dchs150-mqtt

🇬🇧 [English version](README.md)

Inoffizielle Firmware-Erweiterung für den **D-Link DCH-S150** (WLAN-Bewegungsmelder, Hardware-Revision A).
Nach dem Ende des mydlink-Clouddienstes macht sie das Gerät wieder nutzbar: Bewegungen werden lokal per **MQTT**
gemeldet, die Einstellungen erfolgen über eine passwortgeschützte Weboberfläche, der Status ist zusätzlich per
**REST** abrufbar. Keine Cloud, keine App.

> **Hinweis:** Dieses Projekt steht in keiner Verbindung zu D-Link. „D-Link“, „mydlink“ und „DCH-S150“ sind Marken
> ihrer jeweiligen Inhaber. Das Repository enthält **keine** Firmware oder Software von D-Link. Das Build-Skript
> erzeugt das Image lokal aus der Original-Firmware, die du selbst bei D-Link herunterlädst.

## Funktionen

- Bewegungserkennung direkt über den PIR-Interrupt des Kernels
- MQTT 3.1.1 mit optionalem Benutzer/Passwort, Last Will, alle Nachrichten retained
- Konfigurierbare Ruhezeit bis „keine Bewegung“
- Uhrzeit per NTP, Zeitstempel der letzten Bewegung (UTC)
- Weboberfläche auf Deutsch und Englisch mit den Reitern Status, Einstellungen und Admin; alle Aktionen laufen im Hintergrund über die
  REST-Schnittstelle, mit automatischem Warte-Dialog während eines Neustarts (HTTP Basic Auth)
- REST-Endpunkte `/api/status` und `/api/motion`
- Firmware-Update direkt über die Weboberfläche (Mod-Versionen oder zurück zur Original-Firmware)
- Einstellbarer Hostname, der per DHCP an den Router gemeldet wird
- Protokoll des letzten fehlgeschlagenen WLAN-Verbindungsversuchs in der Oberfläche
- Automatischer Rückfall ins Setup-WLAN, wenn das Heim-WLAN nicht erreichbar ist
- Die D-Link-Software (mydlink-Cloud, HNAP, Webserver) wird gar nicht erst gestartet, die Mod hat einen eigenen Systemstart

## Unterstützte Firmware

| Datei | SHA-256 | Status |
|---|---|---|
| `DCHS150A2_FW123B01.bin` (aus `DCH-S150_REVA_FIRMWARE_v1_23B01.zip`) | `bd3d44e2…10ba5` | getestet |

Andere Versionen lehnt `build.sh` ab (mit `FORCE=1` erzwingbar, dann aber ungetestet).

## Original-Firmware besorgen

Die Firmware 1.23B01 gibt es bei D-Link, zum Beispiel im Support-Verzeichnis
`https://support.dlink.com/resource/products/DCH-S150/REVA/`. Lege die ZIP-Datei in den Ordner `firmware/`.
Er wird von git ignoriert.

## Bauen

### Linux (Debian/Ubuntu, auch WSL)

```sh
sudo apt install python3 python3-pip squashfs-tools unzip
pip install ziglang          # Cross-Compiler fuer MIPS
./build.sh firmware/DCH-S150_REVA_FIRMWARE_v1_23B01.zip
```

### Docker (z. B. macOS, Windows)

```sh
docker build -t dchs150-build .
docker run --rm -v "$PWD":/work dchs150-build firmware/DCH-S150_REVA_FIRMWARE_v1_23B01.zip
```

Ergebnis: `build/DCHS150_MOD_mqtt_v<version>.bin`. Root-Rechte sind nicht nötig. Am Ende zeigt das Skript alle
Änderungen gegenüber dem Original an:

```
~ /etc/rc.d/rcS          (D-Link-Start "control_center" durch mod_init.sh ersetzt)
+ /usr/sbin/dchmqttd     (MQTT-/Web-Daemon)
+ /usr/sbin/mod_init.sh  (Systemstart: WLAN-Treiber, Client oder Setup-WLAN)
+ /usr/sbin/mod_dhcp.sh  (DHCP-Skript)
+ /version.mod
```

Kernel, Bootloader und alle übrigen Dateien bleiben unverändert.

## Flashen

1. Sensor ausstecken. Den Reset-Knopf mit einer Nadel gedrückt halten und den Sensor wieder einstecken.
2. Halten, bis die LED **rot blinkt** (ca. 10 s). Das ist der Recovery-Modus des Bootloaders.
3. Mit dem WLAN `DCH-S150-XXXX` verbinden und http://192.168.0.60 öffnen.
4. Das erzeugte Image auswählen und hochladen. Das Gerät startet danach neu.

Erscheint statt der Upload-Seite eine Login-Seite, ist das Gerät normal gestartet. Dann Schritt 1 wiederholen.

## Update über die Weboberfläche

Ist die Mod-Firmware einmal installiert, geht jedes weitere Update ohne Recovery-Modus: In der Oberfläche unter
Reiter **Admin** unter **Firmware-Update** die `.bin`-Datei wählen, **Hochladen und prüfen**, dann **Jetzt flashen**. Das Image wird vorher
vollständig geprüft (Signatur, Prüfsumme, Kernel, Dateisystem, Größe). Akzeptiert werden Mod-Images und die
Original-Firmware von D-Link. Während des Schreibens (ca. 1–2 Minuten) das Gerät nicht vom Strom trennen.
Sollte trotzdem etwas schiefgehen, bleibt der Recovery-Modus des Bootloaders als Rettungsweg.

## Ersteinrichtung

1. Nach dem Flashen öffnet das Gerät nach etwa 20 Sekunden das offene Setup-WLAN `DCH-S150-XXXX`.
2. http://192.168.0.60 öffnen, Anmeldung mit **admin / admin**, eigenes Passwort festlegen.
3. WLAN (nur 2,4 GHz) und MQTT-Broker eintragen und speichern. Das Gerät startet neu und verbindet sich.
4. Die neue IP-Adresse steht im Router. Dort ist die Weboberfläche weiterhin erreichbar.

## MQTT

Basis-Topic standardmäßig `dch-s150/<letzte 4 Stellen der MAC>`, in der Oberfläche änderbar.

| Topic | Inhalt |
|---|---|
| `<basis>/motion` | `ON` / `OFF` |
| `<basis>/state` | JSON, z. B. `{"motion":true,"last_motion":"2026-11-23T07:59:28Z","last_motion_ts":1795420768,"ip":"10.0.0.8","hostname":"dch-s150-91da","rssi":-58,"uptime":3600}` |
| `<basis>/status` | `online` / `offline` (Last Will) |

## REST

| Endpunkt | Antwort |
|---|---|
| `GET /api/status` | JSON mit Bewegung, letzter Bewegung, Sekunden seit Bewegung, MQTT-/NTP-Status, IP, Signal, Laufzeit |
| `GET /api/motion` | `ON` / `OFF` |
| `GET /api/config` | Aktuelle Einstellungen als JSON (Passwörter werden nie ausgegeben, nur `has_wifi_psk` / `has_mqtt_pass`) |
| `POST /api/config` | Einstellungen ändern (Formular-kodiert, nur mitgesendete Felder werden geändert); Antwort `{"ok":true,"reboot":…}` |
| `POST /api/password` | Passwort der Weboberfläche ändern (`pw1`, `pw2`) |
| `POST /api/reboot` | Neustart |
| `POST /api/upload`, `POST /api/flash` | Firmware-Image hochladen und prüfen, danach schreiben |

Alle Endpunkte nutzen dasselbe Passwort (Basic Auth, Benutzer `admin`). Für `/api/status` und `/api/motion` lässt sich
der Lesezugriff ohne Passwort freigeben. Beispiel: `curl -u admin:PASSWORT -d off_delay=60 http://<ip>/api/config`

## Verhalten

- **WLAN nicht erreichbar beim Start:** zwei Versuche mit Neustart, danach 10 Minuten Setup-WLAN, dann erneuter Versuch.
  Die Ursache des letzten Fehlversuchs (sichtbare Netze, Meldungen von `wpa_supplicant`) zeigt die Oberfläche unter
  **Letzter WLAN-Fehler** an.
- **WLAN fällt im Betrieb aus:** nach 5 Minuten ohne Verbindung Neustart.
- **Reset-Knopf im laufenden Betrieb drücken:** löscht alle Einstellungen (WLAN, MQTT, Passwort, Hostname) und startet
  ins Setup-WLAN neu. Danach wieder mit `admin` / `admin` anmelden.
- **Hostname:** Standard `dch-s150-<MAC-Endung>`, in der Oberfläche änderbar, wird per DHCP an den Router gemeldet.
- **Telnet** ist standardmäßig aus und kann in der Oberfläche eingeschaltet werden (ohne Passwort, nur zur Fehlersuche).
- **Notausgang:** Wird per Telnet die Datei `/dch/mod/use_dlink` angelegt, startet beim nächsten Neustart wieder die
  Original-Software von D-Link. Datei löschen, um zur Mod zurückzukehren.
- **Startprotokoll:** Jeder Start wird in `/dch/mod/boot.log` protokolliert (letzte ~4 KiB, übersteht Neustarts), per Telnet einsehbar.
- **LED:** grün = alles in Ordnung (in den Einstellungen abschaltbar), orange = startet / verbindet,
  orange blinkend = Setup-WLAN, rot = keine WLAN-Verbindung, rot blinkend = MQTT-Broker nicht erreichbar,
  grün blinkend = Firmware-Update oder Reset. Optional leuchtet die LED bei jeder Bewegung eine Sekunde orange
  (standardmäßig aus, praktisch für einen Gehtest beim Montieren).
- Einstellungen liegen in `/dch/mod/` auf der beschreibbaren JFFS2-Partition und überstehen Neustarts und Updates.

## Zurück zur Original-Firmware

Recovery-Modus wie oben und die originale `.bin`-Datei von D-Link hochladen.

## Technische Details

- SoC Qualcomm Atheros QCA9531 (MIPS 24Kc, big endian), 8 MB Flash, 32 MB RAM, Linux 2.6.31
- Image-Format und Prüfsumme: siehe Kommentar in `dchpack.py`
- Bewegung: Zähler der Zeile `PIR Motion Detection` in `/proc/interrupts`
- Systemstart: `mod_init.sh` ersetzt den D-Link-`control_center`, lädt die WLAN-Treiber selbst und legt entweder
  `ath1` (Client, `wpa_supplicant` + `udhcpc`) oder `ath0` (Setup-Access-Point, `hostapd` + `udhcpd`) an
- `dchmqttd` ist statisch gegen musl gelinkt (Zig als Cross-Compiler) und läuft daher unabhängig von der uClibc
  der Original-Firmware
- Testen ohne Hardware: `DCH_CFG`, `DCH_IRQ`, `DCH_MODE`, `DCH_PORT`, `DCH_STDERR=1`, `DCH_NOREBOOT=1` setzen und
  mit `qemu-mips-static` starten

## Sicherheit

Die Weboberfläche nutzt unverschlüsseltes HTTP mit Basic Auth, MQTT läuft ohne TLS. Das Gerät gehört in ein
vertrauenswürdiges Heimnetz und darf nicht aus dem Internet erreichbar sein. Die Basis (Kernel, BusyBox) stammt
von 2018 und erhält keine Sicherheitsupdates.

## Haftungsausschluss

Benutzung auf eigene Gefahr. Das Flashen fremder Firmware kann das Gerät unbrauchbar machen und die Garantie
erlöschen lassen. Der Recovery-Modus liegt im Bootloader und wird nicht verändert, ein Zurückspielen der
Original-Firmware war in Tests jederzeit möglich.

## Lizenz

Der Code in diesem Repository steht unter der MIT-Lizenz (siehe `LICENSE`). Ein erzeugtes Firmware-Image enthält
Software von D-Link sowie Drittsoftware unter eigenen Lizenzen (u. a. GPL) und ist **nicht zur Weiterverbreitung
bestimmt**. Bitte keine fertigen Images veröffentlichen. Jeder baut sein Image selbst aus der Original-Firmware.
Das kompilierte `dchmqttd` enthält die C-Bibliothek musl (MIT-Lizenz).
