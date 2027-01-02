# Garmin ESP Bridge

**Sync your Garmin watches without a phone.** A small ESP32 board takes the phone's place: it stays connected to your watches over Bluetooth, collects their activities, steps and heart rate, and hands them to you or to your own server over Wi-Fi.

<p>
  <img src="docs/screenshots/overview.png" width="62%" alt="Overview with two watches: a Forerunner 935 with 8,432 steps today, and a Forerunner 55 that is being synced">
  <img src="docs/screenshots/phone-dark.png" width="32%" alt="The same page on a phone, in dark mode">
</p>

- **All your watches at once.** Up to three stay connected and are synced in turn.
- **Your data stays yours.** Download the original FIT files, or have them sent to your own server.
- **Messages on the wrist.** Show a notification with buttons on the watch you choose, and get the answer back.
- **Looks after itself.** It updates over Wi-Fi, makes room when its storage fills up, and tells you on the watch when uploads stop.

> **Status: experimental hobby project.** It works end to end for the author's setup (see [What works](#what-works)), but it is unofficial, has no login on its web UI, and is not affiliated with or endorsed by Garmin.

**Get going:** [flash a board](#prebuilt-firmware), then follow [Getting started](#getting-started). The [Forerunner 935 and 55](#supported-watches) have been tried.

## A look around

| | |
| --- | --- |
| **Watches.** Add one by tapping it and typing the PIN it shows. Each can be reconnected or forgotten by itself. | <img src="docs/screenshots/watch.png" width="480" alt="Watches tab with two paired watches and one nearby to add"> |
| **Notifications.** Pick a watch, write a message, and see which button was pressed. The tab also explains the API. | <img src="docs/screenshots/notifications.png" width="480" alt="Notifications tab with a test message for the Forerunner 935"> |
| **Webhooks.** New files and health data go to an endpoint of yours: one for all watches, or one each. | <img src="docs/screenshots/webhooks.png" width="480" alt="Webhooks tab with an endpoint for all watches"> |

The screenshots show made-up data.

## Features

- **Several watches.** Up to three are paired and stay connected at the same time while they are near. You read the PIN off the watch screen and enter it in the web UI or on the serial console. Pairings persist across reboots.
- **Automatic activity sync.** Each watch is synced when it connects, whenever it announces a new file, and every 10 minutes, one watch at a time. Each download is CRC-checked per chunk. Files are stored in SPIFFS as `<type>_<timestamp>_<index>.fit` and deduplicated by name and size. If a second watch has a file of the same name, its serial number is added to the name so neither is overwritten.
- **Optional archiving.** It can mark files as archived on the watch once they are safe. Without it, a watch stops handing over all-day data after about a day. See [Archiving](#archiving).
- **Web UI.** Lets you browse files by watch (model and serial number, read from each FIT file) and download them, trigger a sync, add and forget watches, configure Wi-Fi and change settings.
- **Wi-Fi provisioning.** With no saved network the device opens a captive-portal hotspot (`GarminESP-XXXX`) so you can pick your network from a phone. With several access points of the same name it joins the strongest, looks again every hour (every 10 minutes while the signal is weak) and moves when another is clearly better.
- **Steps and heart rate.** After each sync the watch is asked for today's step count and the current heart rate, which are shown per watch on the **Overview** tab. The history comes from its monitoring files.
- **Webhooks.** New FIT files, and steps and heart rate, can be posted to endpoints of your choice: one for all watches, or a different one per watch. See [Webhooks](#webhooks).
- **Notifications with buttons.** `POST /api/notify` shows a message on the watch you name, and the button that was pressed is posted back to an address of your choice. See [Notifications](#notifications).
- **Firmware updates over Wi-Fi.** It checks this repository's GitHub releases daily and installs compatible versions by itself. See [Firmware updates](#firmware-updates).
- **Web-request proxy.** Connect IQ web requests (GFDI protobuf `HttpService`) are executed by the ESP32 over HTTP/HTTPS, and the responses are converted back to Garmin's JSON encoding.

## Supported watches

| Watch | Connection and file sync | Notifications |
| --- | --- | --- |
| Forerunner 935 | Tested on a real watch | Tested on a real watch |
| Forerunner 55 | Tested on a real watch | Tested on a real watch |

Gadgetbridge drives both with the same pairing, Multi-Link/GFDI, file sync and notification messages, and no model-specific handling. So does this firmware.

Other watches that speak the same protocol may work, but nothing else has been tried. If one connects but does not sync, look for the `GATT_DONE` and `DEVINFO` lines on the serial console: they show which Multi-Link characteristics were found and what model the watch reports.

## What works

Verified on a real Forerunner 935, and where marked on a Forerunner 55 (FR55) as well:

- Pairing, bond reuse, Multi-Link GFDI, and the file directory listing (also FR55).
- FIT download with CRC checking, SPIFFS storage and deduplication (also FR55), and the archive flag.
- Today's steps and the current heart rate, read live after a sync (also FR55).
- Webhooks over HTTPS, more than a hundred deliveries in a row, and making room by deleting what was delivered.
- Two watches connected at the same time for most of a day, both syncing, and a notification to each with the right answer from each.
- Auto-sync and the reconnect loop. A real activity was synced automatically and decoded with [fitparse](https://github.com/dtcooper/python-fitparse).
- The Wi-Fi captive portal and provisioning flow, and the web UI.
- Notifications with named buttons, with and without an alert, and the answer coming back (also FR55).
- Firmware updates: an unattended update from v0.6.0 to v0.6.1 over Wi-Fi, during a Bluetooth sync.
- The web-request proxy against real HTTPS and LAN HTTP endpoints, using the built-in `pbtest` self-test (not yet with a real watch app).

Not yet done or not yet proven:

- Posting the answer to a notification to its `reply` address, and the accept/decline style of buttons, with a real watch.
- A real Connect IQ app (for example HassControl) making a request through the proxy. OAuth-style login requests are **not** supported, so use a long-lived access token in the app's settings.
- Returning to the previous version after a bad update, on real hardware. It has been run in QEMU.
- Three watches at the same time; two have been tried.
- A long run. The author's device has so far run for a day at a time, not for months.
- A login for the web UI.

## Hardware

- A classic ESP32 board. It was developed on an ESP32-D0WDQ6 with 4 MB flash, no PSRAM and a CH340 USB-serial chip.
- One to three supported Garmin watches with their other sync paths (Garmin Connect on your phone, Wi-Fi sync) turned off. If another device syncs first, the watch may hand the activity to it and the ESP32 will not see it.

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

This erases saved Wi-Fi settings and the pairings.

### Upgrading from a version without OTA (0.3.0 or earlier)

These versions use a different flash layout, so the first upgrade has to be done once over USB. **Download your activity files first**: the storage area moves and is reformatted. Flashing the images individually keeps the Wi-Fi settings and pairings:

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
4. Put a watch in pairing mode, tap it on the **Watches** tab, then enter the PIN shown on the watch screen. Do the same with the others, up to three.
5. From then on they are synced whenever they are near. Download files from the **Files** tab, or set up a [webhook](#webhooks).

> **Security note:** the web UI has no authentication and the provisioning hotspot is open. Don't expose the device to untrusted networks.

## Webhooks

Set them on the **Webhooks** tab. FIT files and health data are configured separately. Each has an endpoint for all watches, and every watch can use that one, its own, or none.

| Event type | Sent | Body |
| --- | --- | --- |
| `garmin_esp.file.synced` | For each new FIT file | The file (`application/vnd.ant.fit`); the event is in the `ce-*` headers |
| `garmin_esp.health.state` | After a sync that brought newer data | Steps today and the last heart rate |
| `garmin_esp.health.history` | For each monitoring file with new measurements | Every step count and heart rate in it |
| `garmin_esp.test` | With **Send a test** | A short message |

They follow published formats:

- **Envelope:** [CloudEvents 1.0](https://github.com/cloudevents/spec/blob/v1.0.2/cloudevents/bindings/http-protocol-binding.md). Files use binary mode, health data structured mode (`application/cloudevents+json`).
- **Steps:** IEEE 1752.1 `physical-activity`, with the steps as `base_movement_quantity`. **Each count is the total since local midnight**, up to `end_date_time`, so take the last one of a day rather than adding them up. In the history, walking and running are counted separately.
- **Heart rate:** Open mHealth `heart-rate` 2.0; IEEE 1752.1 has no schema for it.
- **Signing and retries:** [Standard Webhooks](https://www.standardwebhooks.com). With a secret (`whsec_…`), requests carry `webhook-id`, `webhook-timestamp` and `webhook-signature`. The signature covers the body, not the `ce-*` headers.

Any 2xx answer counts as delivered. Otherwise an event is tried up to 10 times over about three days, and `Retry-After` is respected. `410 Gone` stops the endpoint until it is saved again, and redirects are not followed. An event can arrive twice but keeps its `webhook-id`, so use that to skip duplicates. Up to 128 events wait, also across a restart; after that the oldest is dropped. **Send what is stored** queues what is already on the device.

HTTPS certificates are checked against public authorities, so a self-signed endpoint on your network needs plain HTTP.

The same over HTTP: `GET /api/watches`, `GET /api/webhooks`, and

    curl -X POST http://DEVICE/api/webhooks -d '{"kind": "files", "serial": 0, "mode": "own", "url": "https://example.net/fit", "secret": "whsec_…"}'

`kind` is `files` or `health` (which also takes `state` and `history` as booleans), `serial` is a watch or 0 for all, and `mode` is `global`, `own` or `off`.

### Steps and heart rate

These need the watch's monitoring files, which are fetched unless **Settings → Steps and heart rate** is off. **Settings → Sleep and other files** (`alltypes` on the console) is separate: it adds sleep and metrics files.

### Archiving

A Forerunner 935 and a Forerunner 55 list at most 75 monitoring files and 20 sleep files that are not archived. With a sync every 10 minutes that is reached in about a day, and then no new all-day data arrives; live steps, heart rate and activities go on. The watch keeps recording, and hands over the rest, batch by batch, as soon as files are archived. A Forerunner 935 that had been full for three days handed over all of its monitoring files from that time but one, which it never listed; why is not known.

**Settings → Archive files on the watch** marks files as archived: with a webhook for FIT files, those it has received; without one, those that are stored on the device. This includes files from before it was switched on. It is off by default, as Garmin Connect does not see archived files afterwards and it cannot be undone.

`archive once SERIAL` on the console does it a single time on one watch.

### Storage and failed uploads

- When the storage is 55% full, the oldest files are deleted until it is at 45% (the file system fails when it is much fuller), activities as well as the others, but only those that the webhook for FIT files has received. Files it has not are sent first. Without a webhook nothing is deleted, and no more files are fetched once it is 65% full.
- What was uploaded is remembered, and not fetched from the watch again after it is deleted here.
- When uploads have failed for 3 hours, every paired watch gets a notification, once a day between 8:00 and 21:00, until they work again. A watch that is out of reach gets it when it is back.

## Notifications

    curl -X POST http://DEVICE/api/notify -d '{"watch": 1234567890, "id": 1, "title": "Feed the chickens", "body": "Have you done this?",
      "yes": "Done", "no": "Not yet", "alert": true, "reply": "https://example.net/answer"}'

- `watch` is required: the serial number of the watch the message is for, as listed by `GET /api/watches`. No other watch gets it. If its link breaks, it is shown again when that watch is back.
- The reply is `{"ok": true}` once it is on its way, and `{"ok": false, "msg": "…"}` when that watch is not connected or has not asked for notifications, so the sender can try another way.
- `yes` and `no` are labels of up to 15 bytes; leave them out for a message without buttons. The same `id` for the same watch replaces a message, and `DELETE /api/notify?watch=1234567890&id=1` takes it away.
- Whether a notification vibrates or sounds is up to the watch's own settings; there is nothing in the message to change that. `"alert": true` rings the watch for 3 seconds as well, with the command behind Garmin's “Find my watch”. `GET /api/notify` shows as `can_alert` whether the watch has it.
- The answer is posted to `reply` as `{"id": 1, "watch": 1234567890, "answer": "yes"}`, with `no` or `dismissed` as the other answers. It is tried again for about a minute.
- Watches know one of two styles of buttons, and no capability flag says which. The first message is offered with named buttons. If the watch fetches it without asking for them, it is offered once more with accept and decline, and that is remembered until the link breaks. `GET /api/notify` shows what each watch turned out to know, as `buttons`: `unknown`, `named` or `accept`. `legacy 1` on the console (or `{"key": "legacy", "value": true}` to `/api/config`) uses accept and decline from the start.
- To try it without a server, use the **Notifications** tab, which also documents the API, or `notify Feed the chickens` on the console. Both show the answer.
- `GET /api/notify` lists the paired watches that are near, whether each takes notifications, and its last answer: `{"watches": [{"watch": 1234567890, "connected": true, "ready": true, "buttons": "named", "can_alert": true, "answer": {"id": 1, "answer": "yes"}}]}`. `?watch=1234567890` picks one.

## Watches over HTTP

| Request | Body | Purpose |
| --- | --- | --- |
| `GET /api/watches` | | Each watch: model, `serial`, `address`, whether it is `paired`, `connected`, `ready` and `syncing`, steps, heart rate, last sync. `serial` is `null` until a new watch has introduced itself |
| `POST /api/sync` | `{"watch": 1234567890}` | Sync one watch, or all without a body |
| `GET /api/watch/nearby` | | Garmin devices in pairing mode or near |
| `POST /api/watch/target` | `{"addr": "aa:bb:cc:dd:ee:ff"}` | Pair with one more watch |
| `POST /api/pin` | `{"pin": 123456}` | Enter the PIN it shows |
| `POST /api/watch/disconnect` | `{"addr": "…"}` | Reconnect one watch, or all without a body |
| `POST /api/watch/forget` | `{"addr": "…"}` | Remove a pairing |

## Serial console

Commands can be typed at the console (460800 baud), or sent over Wi-Fi (see [Debugging over Wi-Fi](#debugging-over-wi-fi)):

| Command | Purpose |
| --- | --- |
| `pin N` | Enter the pairing PIN |
| `near`, `target ADDR` | List nearby watches, pair with one of them too |
| `forget ADDR`, `unbond`, `disc` | Remove one pairing, remove all, reconnect all |
| `sync [SERIAL]`, `status` | Sync all watches or one, show the link of each |
| `mem` | Free memory, and what each task has never used of its stack |
| `ls`, `get NAME OFF LEN`, `dump NAME`, `rm NAME\|all` | Inspect and manage stored files |
| `ota check`, `ota install` | Look for a firmware release, install it |
| `ota install TAG` | Install the release with that tag, also an older one or a prerelease |
| `archive 0\|1`, `alltypes 0\|1`, `autodump 0\|1`, `autoupdate 0\|1`, `health 0\|1`, `netdebug 0\|1` | Settings (persisted in NVS) |
| `wifi ap\|forget\|connect SSID PASS\|scan\|info\|roam` | Wi-Fi management (`wifi ap 1` forces the hotspot on) |
| `notify TEXT`, `legacy 0\|1` | Show a test notification on all watches; accept/decline instead of named buttons |
| `pbtest URL [post]` | Run a proxy request without a watch |
| `time UNIX TZ_SECONDS` | Set the clock |

### Debugging over Wi-Fi

Off by default, because the web UI has no login: anyone on the network could read the log and run commands. Turn it on with **Settings → Debugging over Wi-Fi**, then:

- `tools/netlog.py HOST -f` follows the log. The last 7 KB are kept, also across a crash or restart, but not a power cut. File dumps, the full file list of the watch and the raw requests of watch apps, which can hold access tokens, go to the serial port only.
- `tools/netlog.py HOST COMMAND` runs a console command, for example `tools/netlog.py HOST status`.
- To try a build without USB, publish it as a prerelease (tag `v0.7.0-rc.1`, for example), which no device installs by itself, and run `tools/netlog.py HOST ota install v0.7.0-rc.1`. If it cannot get online, the device returns to the version before.

## Repository layout

| Path | Contents |
| --- | --- |
| `main/main.c` | BLE links and pairing, one per watch, Multi-Link, GFDI dispatch, sync state machine, SPIFFS storage, console |
| `main/gfdi.[ch]` | CRC16, Garmin COBS framing, stream decoder, message builder |
| `main/fit.[ch]` | FIT reader: which watch wrote a file, and its messages |
| `main/health.[ch]` | Steps and heart rate from FIT files, and their webhook payloads |
| `main/watches.[ch]` | What is known of each watch, in NVS |
| `main/webhook.[ch]` | Webhook settings, queue, signing and delivery |
| `main/notify.[ch]` | Notifications and their buttons (GFDI 5033-5036) |
| `main/pbhttp.[ch]`, `main/garmin_json.[ch]` | Protobuf `HttpService` handling and Garmin JSON codec |
| `main/wifi_mgr.[ch]` | Station/hotspot management, captive portal DNS, credential storage |
| `main/sent.[ch]` | Which files a webhook has received |
| `main/netlog.[ch]` | Keeps the end of the log for reading over Wi-Fi |
| `main/ota.[ch]`, `main/version.[ch]` | Firmware updates from GitHub releases, semantic-version policy |
| `main/webui.[ch]`, `main/web/index.html` | HTTP API and the single-page UI |
| `tools/` | Host-side helpers (below) |

### Host tools

- `tools/serialhub.py LOG FIFO [--reset]` owns the serial port, logs output to a file, accepts commands through a FIFO (`echo "pin 123456" > FIFO`) and sets the ESP32's clock. Stop it before flashing.
- `tools/fetch.py LOG FIFO OUTDIR [name...]` pulls stored files over the console with per-chunk CRC and retry, then validates the FIT structure.
- `tools/extract.py LOG OUTDIR` reassembles files dumped to a serial log and validates them.
- `tools/lg.sh LOG [n]` shows a readable tail of the log.
- `tools/decode_pbresp.py HEX` decodes a `pbtest` response. It expects the `test_gjson` binary built at `/tmp/test_gjson`.
- `tools/test_fit.c` tests `main/fit.c` and prints the watch behind any FIT files it is given; the command is at its top.
- `tools/test_health.c` and `tools/test_webhook.c` test steps, heart rate and webhooks without a device; the commands are at their tops. `tools/host/` stands in for ESP-IDF. If AddressSanitizer prints `DEADLYSIGNAL` without end, run them with `setarch -R`.
- `tools/test_notify.c` plays the watch against `main/notify.c`; the command is at its top.
- `tools/screenshots.cjs` takes the screenshots above from the web UI with made-up data, and reports errors on any tab.
- `tools/test_version.c` is a host-side test for the update policy. The compile command is at the top of the file.
- `tools/test_gfdi.c` and `tools/test_gjson.c` are host-side tests for the framing and JSON codecs. Compile them with a C compiler against `main/gfdi.c` and `main/garmin_json.c`. The JSON test needs cJSON.

## Credits and licence

The protocol knowledge here comes from the [Gadgetbridge](https://codeberg.org/Freeyourgadget/Gadgetbridge) project (AGPL-3.0), in particular its Garmin support code and `.proto` definitions. Gadgetbridge is not included in this repository; see its source if you want to dig into the protocol.

This project is licensed under the [GNU Affero General Public License v3.0](LICENSE).

Garmin, Forerunner, Garmin Connect and Connect IQ are trademarks of Garmin Ltd. This project is not affiliated with Garmin.
