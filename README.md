# garmin_esp

An ESP32 firmware that stands in for your phone as a Garmin watch's companion device. It pairs with the watch over Bluetooth LE, speaks Garmin's Multi-Link/GFDI protocol, and automatically downloads your activity files (`.fit`) to on-board flash. You can then fetch them from a built-in web UI. It can also proxy the watch's Connect IQ web requests over Wi-Fi.

Developed and tested against a **Garmin Forerunner 935**. The **Forerunner 55** is also supported, but not yet verified on real hardware (see [Supported watches](#supported-watches)).

> **Status: experimental hobby project.** It works end to end for the author's setup (see [What works](#what-works)), but it is unofficial, has no authentication on its web UI, and is not affiliated with or endorsed by Garmin.

## Features

- **BLE pairing and bonding.** The ESP32 acts as the BLE central. You read the PIN off the watch screen and enter it in the web UI or on the serial console. The bond persists across reboots.
- **Automatic activity sync.** It syncs on connect, whenever the watch announces a new file, and every 10 minutes. Each download is CRC-checked per chunk. Files are stored in SPIFFS as `<type>_<timestamp>_<index>.fit` and deduplicated by name and size.
- **Optional archiving.** It can mark files as archived on the watch after a verified download. This is off by default.
- **Web UI.** Lets you list and download files, trigger a sync, choose which watch to bond with, enter the PIN, configure Wi-Fi and change settings.
- **Wi-Fi provisioning.** With no saved network the device opens a captive-portal hotspot (`GarminESP-XXXX`) so you can pick your network from a phone.
- **Notifications with buttons.** `POST /api/notify` shows a message on the watch, and the button that was pressed is posted back to an address of your choice. See [Notifications](#notifications).
- **Firmware updates over Wi-Fi.** It checks this repository's GitHub releases daily and installs compatible versions by itself. See [Firmware updates](#firmware-updates).
- **Web-request proxy.** Connect IQ web requests (GFDI protobuf `HttpService`) are executed by the ESP32 over HTTP/HTTPS, and the responses are converted back to Garmin's JSON encoding.

## Supported watches

| Watch | Connection and file sync | Notifications |
| --- | --- | --- |
| Forerunner 935 | Tested on a real watch | Not tested on a real watch |
| Forerunner 55 | Not tested on a real watch | Not tested on a real watch |

Gadgetbridge drives both with the same pairing, Multi-Link/GFDI, file sync and notification messages, and no model-specific handling. So does this firmware.

Other watches that speak the same protocol may work, but nothing else has been tried. If one connects but does not sync, look for the `GATT_DONE` and `DEVINFO` lines on the serial console: they show which Multi-Link characteristics were found and what model the watch reports.

## What works

Verified on a real Forerunner 935:

- Pairing, bond reuse, Multi-Link GFDI, and the file directory listing.
- FIT download with CRC checking, SPIFFS storage, deduplication and the archive flag.
- Auto-sync and the reconnect loop. A real activity was synced automatically and decoded with [fitparse](https://github.com/dtcooper/python-fitparse).
- The Wi-Fi captive portal and provisioning flow, and the web UI.
- The web-request proxy against real HTTPS and LAN HTTP endpoints, using the built-in `pbtest` self-test (not yet with a real watch app).

Not yet done or not yet proven:

- **Notifications on a real watch.** The firmware builds, and `tools/test_notify.c` plays the watch's side, but no watch has shown one yet.
- A real Connect IQ app (for example HassControl) making a request through the proxy. OAuth-style login requests are **not** supported, so use a long-lived access token in the app's settings.
- An over-the-air update on real hardware. The updater has been run in QEMU against a mock release server, including rollback, but not over Wi-Fi alongside Bluetooth.
- Uploading FIT files to a remote service (S3/HTTP) and web UI authentication.

## Hardware

- A classic ESP32 board. It was developed on an ESP32-D0WDQ6 with 4 MB flash, no PSRAM and a CH340 USB-serial chip.
- A supported Garmin watch with its other sync paths (Garmin Connect on your phone, Wi-Fi sync) turned off. If another device syncs first, the watch may hand the activity to it and the ESP32 will not see it.

## Build and flash

You need [ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/get-started/) v5.4.x.

```sh
. ~/esp/esp-idf/export.sh
idf.py build
idf.py -p /dev/ttyUSB0 flash
```

### Prebuilt firmware

GitHub Actions builds every push and pull request (`.github/workflows/build.yml`) and uploads the firmware as a workflow artifact. Pushing a tag such as `v0.1.0` also publishes a GitHub release containing `garmin_esp-merged.bin` and the individual images. Flash the merged image to a 4 MB ESP32 at offset 0:

```sh
esptool.py --chip esp32 write_flash 0x0 garmin_esp-merged.bin
```

This erases saved Wi-Fi settings and the watch bond.

### Upgrading from a version without OTA (0.3.0 or earlier)

These versions use a different flash layout, so the first upgrade has to be done once over USB. **Download your activity files first**: the storage area moves and is reformatted. Flashing the images individually keeps the Wi-Fi settings and watch bond:

```sh
esptool.py --chip esp32 write_flash 0x1000 bootloader.bin 0x8000 partition-table.bin \
  0x10000 garmin_esp.bin 0x310000 ota_data_initial.bin
```

## Firmware updates

The device looks for a new [release](https://github.com/smallsam/garmin_esp/releases) two minutes after it starts and then once a day. The semantic version decides what happens:

| New release | Example | Action |
| --- | --- | --- |
| Compatible | 1.2.3 to 1.2.4 or 1.3.0; 0.4.0 to 0.4.1 | Installed automatically |
| Breaking: new major version, or new minor version while the major version is 0 | 1.9.0 to 2.0.0; 0.4.1 to 0.5.0 | Waits for you to press **Install** |
| Prerelease | 1.3.0-rc.1 | Never offered |

Turn automatic installation off with **Settings > Firmware > Update automatically**. **Check now** works either way. Development builds (not built from a tag) never update by themselves.

An update waits for a running sync to finish before it restarts. If the new version does not get back on Wi-Fi within 10 minutes, or crashes or loses power before it has been online for 30 seconds, the device returns to the previous version and does not retry that release by itself.

Downloads are authenticated only by HTTPS to GitHub. Images are not signed separately, so anyone who can publish a release in this repository can update the devices.

### Publishing a release

Push a semantic version tag, or create one when drafting a release on GitHub. The workflow builds the firmware with that version and attaches it to the release:

```sh
git tag v0.4.0 && git push origin v0.4.0
```

Tags with a suffix, such as `v0.5.0-rc.1`, are published as prereleases.

## Flash layout

The flash layout is in `partitions.csv`: two 1.5 MB app slots for OTA updates and about 0.93 MB of SPIFFS for activity files. The console runs on UART0 at 460800 baud and BLE uses NimBLE in central-only mode (see `sdkconfig.defaults`).

## Getting started

1. Flash the firmware and power the board.
2. Join the `GarminESP-XXXX` hotspot from a phone. It is open, and the captive portal should open the UI. Choose your Wi-Fi network on the **Wi-Fi** tab.
3. Open the UI at the device's IP address, which is shown in the header.
4. Put the watch in pairing mode and select it as the target, then enter the PIN shown on the watch screen.
5. Once paired, sync runs automatically. Download files from the **Files** tab.

> **Security note:** the web UI has no authentication and the provisioning hotspot is open. Don't expose the device to untrusted networks.

## Notifications

    curl -X POST http://DEVICE/api/notify -d '{"id": 1, "title": "Feed the chickens", "body": "Have you done this?",
      "yes": "Done", "no": "Not yet", "reply": "https://example.net/answer"}'

- The reply is `{"ok": true}` once it is on its way, and `{"ok": false}` when the watch is not connected or has not asked for notifications, so the sender can try another way.
- `yes` and `no` are labels of up to 15 bytes; leave them out for a message without buttons. The same `id` replaces a message, and `DELETE /api/notify?id=1` takes it away.
- The answer is posted to `reply` as `{"id": 1, "answer": "yes"}`, with `no` or `dismissed` as the other answers. It is tried again for about a minute.
- Watches know one of two styles of buttons, and no capability flag says which. The first message is offered with named buttons. If the watch fetches it without asking for them, it is offered once more with accept and decline, and that is remembered until the link breaks. `/api/status` shows what the watch turned out to know, as `watch.buttons`: `unknown`, `named` or `accept`. `legacy 1` on the console (or `{"key": "legacy", "value": true}` to `/api/config`) uses accept and decline from the start.
- To try it without a server: `notify Feed the chickens` on the console, which prints the answer.

## Serial console

Commands can be typed at the console (460800 baud) or sent through the web UI:

| Command | Purpose |
| --- | --- |
| `pin N` | Enter the pairing PIN |
| `unbond`, `disc` | Clear bonds, disconnect |
| `target ADDR`, `near` | Set the watch address, list nearby BLE devices |
| `sync`, `status` | Start a sync, show link status |
| `ls`, `get NAME OFF LEN`, `dump NAME`, `rm NAME\|all` | Inspect and manage stored files |
| `ota check`, `ota install` | Look for a firmware release, install it |
| `archive 0\|1`, `alltypes 0\|1`, `autodump 0\|1`, `autoupdate 0\|1` | Settings (persisted in NVS) |
| `wifi ap\|forget\|connect SSID PASS\|scan\|info` | Wi-Fi management (`wifi ap 1` forces the hotspot on) |
| `notify TEXT`, `legacy 0\|1` | Show a test notification; accept/decline instead of named buttons |
| `pbtest URL [post]` | Run a proxy request without a watch |
| `time UNIX TZ_SECONDS` | Set the clock |

## Repository layout

| Path | Contents |
| --- | --- |
| `main/main.c` | BLE link and pairing, Multi-Link, GFDI dispatch, sync state machine, SPIFFS storage, console |
| `main/gfdi.[ch]` | CRC16, Garmin COBS framing, stream decoder, message builder |
| `main/notify.[ch]` | Notifications and their buttons (GFDI 5033-5036) |
| `main/pbhttp.[ch]`, `main/garmin_json.[ch]` | Protobuf `HttpService` handling and Garmin JSON codec |
| `main/wifi_mgr.[ch]` | Station/hotspot management, captive portal DNS, credential storage |
| `main/ota.[ch]`, `main/version.[ch]` | Firmware updates from GitHub releases, semantic-version policy |
| `main/webui.[ch]`, `main/web/index.html` | HTTP API and the single-page UI |
| `tools/` | Host-side helpers (below) |

### Host tools

- `tools/serialhub.py LOG FIFO [--reset]` owns the serial port, logs output to a file, accepts commands through a FIFO (`echo "pin 123456" > FIFO`) and sets the ESP32's clock. Stop it before flashing.
- `tools/fetch.py LOG FIFO OUTDIR [name...]` pulls stored files over the console with per-chunk CRC and retry, then validates the FIT structure.
- `tools/extract.py LOG OUTDIR` reassembles files dumped to a serial log and validates them.
- `tools/lg.sh LOG [n]` shows a readable tail of the log.
- `tools/decode_pbresp.py HEX` decodes a `pbtest` response. It expects the `test_gjson` binary built at `/tmp/test_gjson`.
- `tools/test_notify.c` plays the watch against `main/notify.c`; the command is at its top.
- `tools/test_version.c` is a host-side test for the update policy. The compile command is at the top of the file.
- `tools/test_gfdi.c` and `tools/test_gjson.c` are host-side tests for the framing and JSON codecs. Compile them with a C compiler against `main/gfdi.c` and `main/garmin_json.c`. The JSON test needs cJSON.

## Credits and licence

The protocol knowledge here comes from the [Gadgetbridge](https://codeberg.org/Freeyourgadget/Gadgetbridge) project (AGPL-3.0), in particular its Garmin support code and `.proto` definitions. Gadgetbridge is not included in this repository; see its source if you want to dig into the protocol.

This project is licensed under the [GNU Affero General Public License v3.0](LICENSE).

Garmin, Forerunner, Garmin Connect and Connect IQ are trademarks of Garmin Ltd. This project is not affiliated with Garmin.
