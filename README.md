# dchs150-mqtt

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
- Web interface for Wi-Fi, MQTT, sensor and system settings (HTTP Basic Auth)
- REST endpoints `/api/status` and `/api/motion`
- Automatic fallback to the setup Wi-Fi if the home network is unreachable
- mydlink cloud, HNAP and the D-Link web server are shut down during operation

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

Result: `out/DCHS150_MOD_mqtt_v<version>.bin`. Root privileges are not required. At the end, the script lists all
changes compared to the original:

```
~ /etc/rc.d/rcS          (one line appended that starts mod_boot.sh)
+ /usr/sbin/dchmqttd     (MQTT/web daemon)
+ /usr/sbin/mod_boot.sh  (boot sequence)
+ /usr/sbin/mod_dhcp.sh  (DHCP script)
+ /version.mod
```

The kernel, bootloader and all other files remain unchanged.

## Flashing

1. Unplug the sensor. Press and hold the reset button with a pin and plug the sensor back in.
2. Keep holding until the LED **blinks red** (about 10 s). This is the bootloader's recovery mode.
3. Connect to the Wi-Fi `DCH-S150-XXXX` (password on the label) and open http://192.168.0.60.
4. Select the generated image and upload it. The device reboots afterwards.

If a login page appears instead of the upload page, the device has booted normally. Repeat step 1 in that case.

## Initial setup

1. After flashing, the device opens the setup Wi-Fi `DCH-S150-XXXX` after about a minute.
2. Open http://192.168.0.60, log in with **admin / admin** and set your own password.
3. Enter your Wi-Fi (2.4 GHz only) and MQTT broker and save. The device reboots and connects.
4. The new IP address is shown in your router. The web interface remains reachable there.

## MQTT

The base topic defaults to `dch-s150/<last 4 digits of the MAC>` and can be changed in the web interface.

| Topic | Content |
|---|---|
| `<base>/motion` | `ON` / `OFF` |
| `<base>/state` | JSON, e.g. `{"motion":true,"last_motion":"2026-11-23T07:59:28Z","last_motion_ts":1795420768,"ip":"10.0.0.8","rssi":-58,"uptime":3600}` |
| `<base>/status` | `online` / `offline` (Last Will) |

## REST

| Endpoint | Response |
|---|---|
| `GET /api/status` | JSON with motion, last motion, seconds since motion, MQTT/NTP status, IP, signal, uptime |
| `GET /api/motion` | `ON` / `OFF` |

Protected by the same password by default (Basic Auth, user `admin`). Read access without a password can be enabled
in the settings.

## Behavior

- **Wi-Fi unreachable at boot:** two attempts with a reboot each, then 10 minutes in setup Wi-Fi mode, then another attempt.
- **Wi-Fi lost during operation:** reboot after 5 minutes without a connection.
- **Short press of the reset button:** clears the Wi-Fi settings and reboots into setup Wi-Fi mode. The D-Link
  software also handles the button, which may reset the entire configuration (password back to `admin`).
- **Telnet** is off by default and can be enabled in the web interface (no password, for debugging only).
- Settings are stored in `/dch/mod/` on the writable JFFS2 partition and survive reboots and updates.

## Reverting to the original firmware

Enter recovery mode as described above and upload the original `.bin` file from D-Link.

## Technical details

- SoC Qualcomm Atheros QCA9531 (MIPS 24Kc, big endian), 8 MB flash, 32 MB RAM, Linux 2.6.31
- Image format and checksum: see the comment in `dchpack.py`
- Motion: counter of the `PIR Motion Detection` line in `/proc/interrupts`
- Wi-Fi client: detach `ath1` from the `br0` bridge, then `wpa_supplicant` plus `udhcpc`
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
