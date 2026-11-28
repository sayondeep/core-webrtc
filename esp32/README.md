# ESP32 builds

The WebRTC stack in `../src` builds unchanged as an ESP-IDF component (`components/wr`).
Each step that runs on hardware gets a small app here (`stun_probe/`, …).

## Board: ESP32-P4 + C6 Core Board

| Part | Detail |
|---|---|
| Host | ESP32-P4 (rev v3.2), console via CP2102N → `/dev/cu.usbserial-*` |
| Wi-Fi | On-board ESP32-C6 running **esp-hosted slave 2.13.1**, talking to the P4 over **SDIO** |
| SDIO pins (P4 side) | CMD 52 · CLK 51 · D0 50 · D1 49 · D2 48 · D3 47 (slot 1, 4-bit) |
| C6 reset | P4 GPIO 54 → C6 EN (active-high, default) |
| Config | [`boards/esp32p4_c6_core_board.defaults`](boards/esp32p4_c6_core_board.defaults) — included by every app |

Pins come from the internal `esp_hosted_mcu` preset `ESP_HOSTED_P4_C6_CORE_BOARD`; the public
`esp_hosted` 2.13 component has no preset for this board. Function-EV pins (14–19) fail with
`sdmmc_init_ocr … returned 0x107`.

## Toolchain

ESP-IDF 6.2 in a separate worktree, so `~/esp/esp-idf` (v5.5.5) stays intact for esp-matter / KVS:

```bash
. ~/esp/esp-idf-v6.2/export.sh
```

## Build and flash an app (P4)

```bash
cd esp32/stun_probe
idf.py set-target esp32p4
idf.py -p /dev/cu.usbserial-1130 -b 2000000 flash monitor
```

Wi-Fi credentials go in `sdkconfig.defaults.local` next to the app (git-ignored):

```
CONFIG_WR_WIFI_SSID="..."
CONFIG_WR_WIFI_PASSWORD="..."
```

## One-time: C6 esp-hosted slave firmware

Only needed on a new board, or if `esp_hosted` changes major/minor version
(host and slave versions must match — apps pin `espressif/esp_hosted: ~2.13`).

```bash
cd esp32
idf.py create-project-from-example "espressif/esp_hosted^2.13:slave"
mv slave c6_slave && cd c6_slave              # git-ignored, generated
idf.py set-target esp32c6                     # default transport: SDIO
# IDF 6.2's GCC flags esp-hosted code; keep that one warning non-fatal:
echo 'target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error=stringop-overread)' >> main/CMakeLists.txt
idf.py build
cd build && python -m esptool --chip esp32c6 -p <C6 port> -b 115200 \
  --before default-reset --after hard-reset --connect-attempts 10 write-flash "@flash_args"
```

The C6 was flashed through an ESP-Prog-2; its auto-reset into download mode is flaky,
hence `--connect-attempts 10`. Disconnect the programmer afterwards.

## Debugging notes

- `sdmmc_init_ocr … 0x107` → wrong SDIO pins / C6 not running.
- To see the C6's own log, hold the P4 in reset (otherwise a P4 crash loop keeps resetting the C6).
- `Invalid head of packet (0x49)` while flashing → target was running and logging (`I (…)`), not in download mode; retry.
