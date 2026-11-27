# dchs150-mqtt

🇩🇪 [Deutsche Version](README.de.md)

Unofficial firmware extension for the **D-Link DCH-S150** (Wi-Fi motion sensor, hardware revision A).
With the mydlink cloud service shut down, it makes the device useful again: motion is reported locally via **MQTT**,
settings are managed through a password-protected web interface, and the status is also available via **REST**.
No cloud, no app.

> **Note:** This project is not affiliated with D-Link. "D-Link", "mydlink" and "DCH-S150" are trademarks of their
> respective owners. This repository contains **no** firmware or software from D-Link. The build script creates the
> image locally from the original firmware, which you download from D-Link yourself.

## Features

- Motion detection directly via the kernel's PIR interrupt
- MQTT 3.1.1 with optional username/password, Last Will, all messages retained
- Configurable hold time until "no motion"
- Time sync via NTP, timestamp of the last motion (UTC)
- Web interface in German and English with the tabs Status, Settings and Admin; all actions run in the background via the REST API, with an
  automatic wait dialog while the device reboots (HTTP Basic Auth)
- REST endpoints `/api/status` and `/api/motion`
- Firmware updates directly from the web interface (mod releases or back to the original firmware)
- Configurable hostname, reported to the router via DHCP
- Log of the last failed Wi-Fi connection attempt shown in the web interface
- Automatic fallback to the setup Wi-Fi if the home network is unreachable
- The D-Link software (mydlink cloud, HNAP, web server) is not started at all; the mod has its own system start

## Supported firmware

| File | SHA-256 | Status |
|---|---|---|
| `DCHS150A2_FW123B01.bin` (from `DCH-S150_REVA_FIRMWARE_v1_23B01.zip`) | `bd3d44e2…10ba5` | tested |

`build.sh` rejects other versions (can be forced with `FORCE=1`, but then untested).

## Getting the original firmware

Firmware 1.23B01 is available from D-Link, for example in the support directory
`https://support.dlink.com/resource/products/DCH-S150/REVA/`. Put the ZIP file into the `firmware/` folder.
It is ignored by git.

## Building

### Linux (Debian/Ubuntu, also WSL)

```sh
sudo apt install python3 python3-pip squashfs-tools unzip
pip install ziglang          # cross compiler for MIPS
./build.sh firmware/DCH-S150_REVA_FIRMWARE_v1_23B01.zip
```

### Docker (e.g. macOS, Windows)

```sh
docker build -t dchs150-build .
docker run --rm -v "$PWD":/work dchs150-build firmware/DCH-S150_REVA_FIRMWARE_v1_23B01.zip
```

Result: `build/DCHS150_MOD_mqtt_v<version>.bin`. Root privileges are not required. At the end, the script lists all
changes compared to the original:

```
~ /etc/rc.d/rcS          (D-Link start "control_center" replaced by mod_init.sh)
+ /usr/sbin/dchmqttd     (MQTT/web daemon)
+ /usr/sbin/mod_init.sh  (system start: Wi-Fi driver, client or setup Wi-Fi)
+ /usr/sbin/mod_dhcp.sh  (DHCP script)
+ /version.mod
```

The kernel, bootloader and all other files remain unchanged.

## Flashing

1. Unplug the sensor. Press and hold the reset button with a pin and plug the sensor back in.
2. Keep holding until the LED **blinks red** (about 10 s). This is the bootloader's recovery mode.
3. Connect to the Wi-Fi `DCH-S150-XXXX` and open http://192.168.0.60.
4. Select the generated image and upload it. The device reboots afterwards.

If a login page appears instead of the upload page, the device has booted normally. Repeat step 1 in that case.

## Updating from the web interface

Once the mod firmware is installed, further updates no longer require recovery mode: in the web interface under
tab **Admin** under **Firmware-Update**, choose the `.bin` file, click **Hochladen und prüfen** (upload and verify), then **Jetzt flashen**
(flash now). The image is fully verified first (signature, checksum, kernel, file system, size). Both mod images and
the original D-Link firmware are accepted. Do not unplug the device while it is writing (about 1–2 minutes).
Should anything still go wrong, the bootloader's recovery mode remains available as a fallback.

## Initial setup

1. After flashing, the device opens the open setup Wi-Fi `DCH-S150-XXXX` after about 20 seconds.
2. Open http://192.168.0.60, log in with **admin / admin** and set your own password.
3. Enter your Wi-Fi (2.4 GHz only) and MQTT broker and save. The device reboots and connects.
4. The new IP address is shown in your router. The web interface remains reachable there.

## MQTT

The base topic defaults to `dch-s150/<last 4 digits of the MAC>` and can be changed in the web interface.

| Topic | Content |
|---|---|
| `<base>/motion` | `ON` / `OFF` |
| `<base>/state` | JSON, e.g. `{"motion":true,"last_motion":"2026-11-23T07:59:28Z","last_motion_ts":1795420768,"ip":"10.0.0.8","hostname":"dch-s150-91da","rssi":-58,"uptime":3600}` |
| `<base>/status` | `online` / `offline` (Last Will) |

## REST

| Endpoint | Response |
|---|---|
| `GET /api/status` | JSON with motion, last motion, seconds since motion, MQTT/NTP status, IP, signal, uptime |
| `GET /api/motion` | `ON` / `OFF` |
| `GET /api/config` | Current settings as JSON (passwords are never returned, only `has_wifi_psk` / `has_mqtt_pass`) |
| `POST /api/config` | Change settings (form-encoded, only the fields sent are changed); response `{"ok":true,"reboot":…}` |
| `POST /api/password` | Change the web password (`pw1`, `pw2`) |
| `POST /api/reboot` | Reboot |
| `POST /api/upload`, `POST /api/flash` | Upload and verify a firmware image, then write it |

All endpoints use the same password (Basic Auth, user `admin`). Read access to `/api/status` and `/api/motion` without
a password can be enabled in the settings. Example: `curl -u admin:PASSWORD -d off_delay=60 http://<ip>/api/config`

## Behavior

- **Wi-Fi unreachable at boot:** two attempts with a reboot each, then 10 minutes in setup Wi-Fi mode, then another attempt.
  The cause of the last failed attempt (visible networks, `wpa_supplicant` messages) is shown in the web interface
  under **Letzter WLAN-Fehler** (last Wi-Fi error).
- **Wi-Fi lost during operation:** reboot after 5 minutes without a connection.
- **Press the reset button (device running):** deletes all settings (Wi-Fi, MQTT, password, hostname) and reboots
  into setup Wi-Fi mode. Log in again with `admin` / `admin` afterwards.
- **Hostname:** defaults to `dch-s150-<end of MAC>`, can be changed in the web interface, reported to the router via DHCP.
- **Telnet** is off by default and can be enabled in the web interface (no password, for debugging only).
- **Escape hatch:** creating the file `/dch/mod/use_dlink` (via Telnet) starts the original D-Link software again on
  the next boot. Delete the file to return to the mod.
- **Boot log:** each start is logged to `/dch/mod/boot.log` (last ~4 KiB, survives reboots), handy via Telnet.
- **LED:** green = everything OK (can be switched off in the settings), orange = starting / connecting,
  orange blinking = setup Wi-Fi, red = no Wi-Fi connection, red blinking = MQTT broker unreachable,
  green blinking = firmware update or reset. Optionally the LED lights up orange for one second on every motion
  (off by default, useful for a walk test while mounting the sensor).
- Settings are stored in `/dch/mod/` on the writable JFFS2 partition and survive reboots and updates.

## Reverting to the original firmware

Enter recovery mode as described above and upload the original `.bin` file from D-Link.

## Technical details

- SoC Qualcomm Atheros QCA9531 (MIPS 24Kc, big endian), 8 MB flash, 32 MB RAM, Linux 2.6.31
- Image format and checksum: see the comment in `dchpack.py`
- Motion: counter of the `PIR Motion Detection` line in `/proc/interrupts`
- System start: `mod_init.sh` replaces the D-Link `control_center`, loads the Wi-Fi drivers itself and creates either
  `ath1` (client, `wpa_supplicant` + `udhcpc`) or `ath0` (setup access point, `hostapd` + `udhcpd`)
- `dchmqttd` is statically linked against musl (using Zig as cross compiler) and therefore runs independently of the
  original firmware's uClibc
- Testing without hardware: set `DCH_CFG`, `DCH_IRQ`, `DCH_MODE`, `DCH_PORT`, `DCH_STDERR=1`, `DCH_NOREBOOT=1` and
  run it with `qemu-mips-static`

## Security

The web interface uses unencrypted HTTP with Basic Auth, and MQTT runs without TLS. The device belongs in a trusted
home network and must not be reachable from the internet. The base system (kernel, BusyBox) dates from 2018 and
receives no security updates.

## Disclaimer

Use at your own risk. Flashing third-party firmware can render the device unusable and void the warranty. Recovery
mode lives in the bootloader and is not modified; restoring the original firmware was always possible in testing.

## License

The code in this repository is licensed under the MIT License (see `LICENSE`). A generated firmware image contains
software from D-Link as well as third-party software under its own licenses (including GPL) and is **not intended
for redistribution**. Please do not publish prebuilt images. Everyone builds their own image from the original
firmware. The compiled `dchmqttd` includes the musl C library (MIT License).
