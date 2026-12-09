# ESP32 builds

The WebRTC stack in `../src` builds unchanged as an ESP-IDF component (`components/wr`).
**Every step that can run on the P4 is checked there**, not only compiled.

| App | What it runs on the P4 | Done when |
|---|---|---|
| [`unit_tests/`](unit_tests) | All desktop unit tests (`tests/`), unchanged | `… tests, 0 failed` |
| [`peer/`](peer) | `apps/peer.cpp`: web server + WebSocket signaling + our WebRTC peer (port 80, page from flash) | Chrome on the Mac reaches `stable` at `http://<P4 IP>/call.html?role=viewer` |
| [`streamer/`](streamer) | `apps/streamer.cpp`: the streaming part alone; the signaling program runs on the Mac (`./build/signaling --link-bind 0.0.0.0`), linked over TCP. Build with `idf.py -DWR_LINK_HOST=<Mac IP> build` | Chrome on the Mac reaches ICE connected at `http://localhost:8080/call.html?role=viewer` |
| [`stun_probe/`](stun_probe) | `apps/stun_probe.cpp` (Step 9) | Prints the public IP |

Shared pieces: [`components/wr_base`](components/wr_base) (platform layer, sockets, event loop, hashes — shared with the CMAF recorder),
[`components/wr`](components/wr) (the WebRTC stack from `../src`, requires `wr_base`),
[`components/wr_board`](components/wr_board) (NVS + Wi-Fi via the C6),
[`common.cmake`](common.cmake) (sdkconfig defaults order, component path).

## Board: ESP32-P4 + C6 Core Board

| Part | Detail |
|---|---|
| Host | ESP32-P4 (rev v3.2), console via CP2102N → `/dev/cu.usbserial-*` |
| Wi-Fi | On-board ESP32-C6 running **esp-hosted slave 2.13.1**, talking to the P4 over **SDIO** |
| SDIO pins (P4 side) | CMD 52 · CLK 51 · D0 50 · D1 49 · D2 48 · D3 47 (slot 1, 4-bit) |
| C6 reset | P4 GPIO 54 → C6 EN (active-high, default) |
| Memory | 16 MB flash · **32 MB PSRAM** (AP, 200 MHz, x16) — must be enabled (`CONFIG_SPIRAM`), else only ~380 KB internal heap |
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
cd esp32/unit_tests        # or peer, stun_probe
idf.py set-target esp32p4
idf.py -p /dev/cu.usbserial-1130 -b 2000000 flash monitor
```

Wi-Fi credentials go in **`esp32/sdkconfig.defaults.local`** (git-ignored, shared by all apps):

```
CONFIG_WR_WIFI_SSID="..."
CONFIG_WR_WIFI_PASSWORD="..."
```

sdkconfig defaults only seed a **new** `sdkconfig`. After changing the board file or the
credentials, delete `<app>/sdkconfig` (or `idf.py fullclean`) so they are applied.

## Boards

| Board file (`boards/`) | Board | Co-processor | P4 console / flash port |
|---|---|---|---|
| `esp32p4_c6_core_board` (default) | ESP32-P4 + C6 Core Board | ESP32-C6, Wi-Fi 6 2.4 GHz | USB-UART bridge |
| `esp32p4_c5_core_board` | ESP32-P4 + C5 Core Board | ESP32-C5 (dual-band Wi-Fi 6, 8 MB PSRAM, 8 MB flash) | the P4's own USB (`/dev/cu.usbmodem…`) |

A non-default board gets its own build folder and its own `sdkconfig.<board>`:

```bash
cd esp32/peer
idf.py -B build_p4_c5 -DWR_BOARD=esp32p4_c5_core_board build
idf.py -B build_p4_c5 -p <P4 port> -b 2000000 flash monitor
```

`peer` answers calls by default. To make the board place the call (it sends the offer,
like `peer --call` on the desktop; Chrome then starts the DTLS handshake):

```bash
idf.py -DWR_PEER_CALL=ON build      # back to answering: -DWR_PEER_CALL=OFF
```

The two boards use different SDIO pins. Wrong pins show as
`sdmmc_init_ocr: send_op_cond (1) returned 0x107` (nobody answers on the bus): on the
P4 + C5 board the Function-EV pin map (CLK18/CMD19/D0-D3 14-17) fails this way, the Core
Board map (CMD51 CLK50 D0-D3 49,48,53,52, reset 54) works.

## One-time: C5 esp-hosted slave firmware

A new P4 + C5 board has an empty C5 (`invalid header: 0xffffffff` on its console). Same
recipe as for the C6 below, with the C5 as target; its USB-UART bridge resets it reliably:

```bash
cd esp32
idf.py create-project-from-example "espressif/esp_hosted^2.13:slave"
mv slave c5_slave && cd c5_slave              # git-ignored, generated
idf.py set-target esp32c5                     # default transport: SDIO
echo 'target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error=stringop-overread)' >> main/CMakeLists.txt
# Step 39: use the C5's 8 MB of PSRAM. Without it Wi-Fi, esp-hosted and the
# Bluetooth controller share 176 KiB, and the controller refuses to advertise
# (HCI 0x07 "memory capacity exceeded") when Matter starts Bluetooth commissioning.
printf 'CONFIG_SPIRAM=y\nCONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y\n' >> sdkconfig.defaults.esp32c5
idf.py build
cd build && python -m esptool --chip esp32c5 -p <C5 port> -b 2000000 \
  --before default-reset --after hard-reset write-flash "@flash_args"
```

Without the reset and boot lines (an ESP-Prog with only TX/RX/GND), put the C5 in
download mode by hand (hold BOOT, press RESET, release BOOT), flash with
`--before no-reset --after no-reset`, then power-cycle the board.

Its console must then show `ESP-Hosted-MCU Slave FW version :: 2.13.1` and `Transport used :: SDIO only`;
the P4 side prints `Identified slave [esp32c5]`.

## C5 co-processor firmware for esp-hosted 3.1.0 (the RainMaker camera)

`esp32/rainmaker_camera` uses esp-hosted **3.1.0** (the Matter camera is still on 2.13.1).
Host and co-processor must be the same release, so the C5 needs 3.1.0 firmware for it:
esp-hosted's stock co-processor example, plus Bluetooth, PSRAM, and the flash layout of
`c5_slave` above, so the Wi-Fi credentials the C5 keeps survive a change between the two
firmwares. The example is taken from the copy of esp-hosted that a build of the RainMaker
camera downloads:

```bash
cd esp32
cp -R rainmaker_camera/standalone/managed_components/espressif__esp_hosted/examples/wifi/sta/cp c5_slave_v3
cd c5_slave_v3                                # git-ignored, generated
sed -i '' "s/version: '\*'/version: '3.1.0'/" main/idf_component.yml
sed -i '' '/^CONFIG_BT_ENABLED=n$/d' sdkconfig.defaults sdkconfig.defaults.esp32c5
sed -i '' 's/partitions_eh_cp_ota_4m.csv/partitions.esp32c5.csv/' sdkconfig.defaults.esp32c5
cp ../c5_slave/partitions.esp32c5.csv .       # table at 0xc000, settings 0x10000, app 0x20000
printf '%s\n' CONFIG_PARTITION_TABLE_OFFSET=0xc000 \
  CONFIG_BT_ENABLED=y CONFIG_BT_CONTROLLER_ONLY=y CONFIG_BT_LE_HCI_INTERFACE_USE_RAM=y \
  CONFIG_ESP_HOSTED_CP_FEAT_BT=y \
  CONFIG_SPIRAM=y CONFIG_SPIRAM_IGNORE_NOTFOUND=y CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP=y \
  CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=65536 >> sdkconfig.defaults.esp32c5
idf.py set-target esp32c5 build
cd build && python -m esptool --chip esp32c5 -p <C5 port> -b 460800 \
  --before default-reset --after hard-reset write-flash "@flash_args"
```

Bluetooth: the controller for the host's NimBLE (RainMaker provisions over BLE). PSRAM:
without it Wi-Fi, esp-hosted and the Bluetooth controller share the internal RAM; 64 KiB
of internal RAM stays free for DMA (the SDIO buffers).

Stop any P4 firmware built for the other release first (hold the P4 in download mode:
`esptool --chip esp32p4 -p <P4 port> --after no-reset chip-id`): its SDIO retries reset
the C5 through GPIO 54 in the middle of the flashing. The P4's log then shows
`eh_sdio: transport[host]: SDIO 4-bit 40000 kHz CLK=50 CMD=51 ...` and
`coprocessor transport size: 1536`. To go back to 2.13.1 (the Matter camera), flash
`c5_slave` again; the app is at the same address.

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
- `Card init success` then `Not able to connect with ESP-Hosted slave device` (then 0x107 and a host restart)
  → the C6 was not really reset. Seen with the ESP-Prog-2 still attached to the C6: the C6's uptime kept
  running across the P4's "Reset slave using GPIO[54]". Usually works on the next host restart; disconnect
  the programmer to make bring-up reliable.
- To see the C6's own log, hold the P4 in reset (otherwise a P4 crash loop keeps resetting the C6).
- `Invalid head of packet (0x49)` while flashing → target was running and logging (`I (…)`), not in download mode; retry.
