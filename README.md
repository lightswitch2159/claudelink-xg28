# ClaudeLink SL-OL

A RileyLink-compatible bridge for Medtronic pumps, built on a custom
Silicon Labs EFR32ZG28 board. It links AndroidAPS (Bluetooth LE) to the
pump (sub-GHz OOK radio).

**Status: working.** The bridge loops daily with AndroidAPS on a real pump.
Mk2 hardware is built, and firmware updates install over the air. Firmware
`0.9.0-b1` is the first beta-test build.

- **Pumps:** Medtronic, North America 916 MHz and worldwide 868 MHz, chosen
  at runtime by AndroidAPS. 868 MHz is verified with a HackRF only; no
  868 MHz pump has been tested yet.
- **Phone side:** AndroidAPS RileyLink driver, unchanged. The GATT layout
  matches the original RileyLink and OrangeLink devices.
- **Battery:** 1100 mAh LiPo, USB-C charging, fuel gauge reported to
  AndroidAPS.
- **Updates:** OTA from Simplicity Connect, no cable needed.
- **Field diagnostics:** a status summary, a persistent log, crash capture and
  lifetime counters, all readable from a phone (nRF Toolbox, Simplicity
  Connect).

---

## Contents

- [Hardware](#hardware)
- [Firmware overview](#firmware-overview)
- [Building](#building)
- [Flashing and provisioning a new board](#flashing-and-provisioning-a-new-board)
- [OTA updates](#ota-updates)
- [Diagnostics](#diagnostics) (full reference in [docs/diagnostics.md](docs/diagnostics.md))
- [Security notes](#security-notes)
- [Open items](#open-items)
- [Repository layout](#repository-layout)

## Hardware

**SL-OL Mk2**, 4-layer 1.6 mm PCB (JLC04161H-7628 stackup, ENIG).

| Function | Part / pin | Notes |
|---|---|---|
| MCU + radio | EFR32ZG28B312F1024IM48 | Cortex-M33, 1 MB flash. BLE and sub-GHz on one chip (Dynamic Multiprotocol) |
| HF crystal | ECS-390-CDX-1932, 39 MHz | Tuned per board via CTUNE (see [provisioning](#flashing-and-provisioning-a-new-board)) |
| LF clock | internal LFRCO | No 32 kHz crystal fitted |
| Sub-GHz antenna | 0900AD47A2450001E chip antenna | 865–928 MHz, covers both bands. J3 antenna jumper: bridge pads 1–2 |
| Fuel gauge | MAX17048 (I²C on PA06/PA07) | ALRT# routed to PA10, not used by firmware yet |
| Charger | MCP73831 | R16 = 2.2 kΩ, about 455 mA |
| Battery | 1100 mAh LiPo (103035) | |
| Status LED | RGB, common anode on VDD | Cathodes PC06 red (1 kΩ), PC05 green, PC04 blue; active low |
| Buzzer | CPT-9019A piezo, PC00/PC01 | Driven push-pull by TIMER1 CC0/CC1 |
| DFU button | PA08 | Bootloader GPIO activation not built yet (see [open items](#open-items)) |
| Power | slide switch SW1, USB-C | |
| Debug | SWD header: VDD RST GND / IO CLK SWO | |

Mk2 build notes: bridge J3 1–2. Do not fit C20, C26, C27 or the CN3 header
pins.

Mk1 (one unit) runs the same firmware. Its LED and buzzer pins are
unconnected, so those features do nothing on Mk1.

## Firmware overview

Simplicity SDK 2026.6.1, Micrium OS, Bluetooth LE stack plus RAIL on the same
radio (Dynamic Multiprotocol). Most of the source is in `src/`.

| Area | Where | What it does |
|---|---|---|
| RileyLink protocol | `src/aps/` | `subg_rfspy` 2.2 command set (send-and-listen, get packet, register writes, frequency) |
| Line coding | `src/encoding/` | Medtronic 4b6b and Manchester |
| Radio | `src/drivers/rail/` | OOK TX bursts, RX with a ±25 kHz frequency sweep, AFC/RSSI capture, 866–870 and 914–918 MHz |
| BLE | `src/ble/` | RileyLink Insulin Pump Service, Battery Service, Silicon Labs OTA, Debug Log, Nordic UART |
| Battery | `src/drivers/fuel_gauge/` | MAX17048 read every 60 s into the Battery Service |
| LED / buzzer | `src/drivers/indicator/` | Boot self-test and chime, 30 s heartbeat flash, low-battery alert |
| Diagnostics | `src/debug/` | RAM log, BLE/NUS readout, pump link stats, crash capture, watchdog, lifetime counters |

**Power:** the board sleeps in EM2 between events. EM1 is forced only when a
debugger is attached at boot, so power-cycle after flashing before measuring
battery life. The BLE connection uses a 15–30 ms interval with peripheral
latency 4.

**LED heartbeat**, a 120 ms flash every 30 s:
- red: battery ≤ 15 %
- green: AndroidAPS connected
- blue: not connected

At ≤ 10 % battery the buzzer sounds three falling two-tones, repeated hourly.

**GATT services:** new services are appended at the end, so the handles
AndroidAPS uses never move.

| Service | UUID | Use |
|---|---|---|
| Insulin Pump (RileyLink) | `0235733b-99c5-4197-b856-69219c2a3845` | AndroidAPS |
| Battery | `180F` | Battery level for AndroidAPS |
| Device Information | `180A` | Firmware version, model `SL-OL`, hardware revision |
| Silicon Labs OTA | `1d14d6ee-fd63-4fa1-bfa4-8f47b42119f0` | OTA into the AppLoader |
| Debug Log | `d6d7f835-fa31-4405-bb3c-4f4284341846` | Status and paged log (Simplicity Connect) |
| Nordic UART | `6e400001-b5a3-f393-e0a9-e50e24dcca9e` | Text commands and log streaming (nRF Toolbox) |

## Building

The firmware is built from the Simplicity Studio project
`orangelink_xg28`. `src/` mirrors its application sources. The project
file and GATT database are in `project/`.

```bash
cd ~/SimplicityStudio/v6_workspace/orangelink_xg28/cmake_gcc
export ARM_GCC_DIR=…/gcc-…/p POST_BUILD_EXE=…/commander/commander NINJA_EXE_PATH=…/ninja
cmake --build build --config base
commander gbl create SL-OL_fw.gbl --app build/base/orangelink_xg28.s37
```

`tools/build.sh` runs the full CMake workflow. The GATT database
(`autogen/gatt_db.c/.h`) is generated from
`project/config/btconf/gatt_configuration.btconf` with the SDK's
`bluetooth_bgbuild/bgbuild.py`.

## Flashing and provisioning a new board

SWD with a J-Link at 1000 kHz. J-Link pins: 1 VTref → VDD, 7 SWDIO → IO,
9 SWCLK → CLK, 4 GND → GND, 15 RESET → RST (optional). Never connect pin 19.

```bash
O=(--device EFR32ZG28B312F1024IM48 --speed 1000)
commander flash "${O[@]}" bt-bootloader-apploader.s37  # bootloader + AppLoader, 0x08000000 (sl_ol_bootloader project)
commander flash "${O[@]}" orangelink_xg28.s37          # application, 0x08012000
commander flash "${O[@]}" --patch 0x0FE00100:0x0038:2  # CTUNE (56 for the ECS crystal)
commander flash "${O[@]}" --patch 0x0FE00200:0x0002:2  # board revision: 1 = Mk1, 2 = Mk2
```

- **CTUNE** is a per-board value in the user data page. Firmware falls back
  to 144 (the Mk1 crystal) when it isn't set. ECS boards start at 56. Check
  each board against a pump with a HackRF; the ECS crystal moves only about
  0.4 kHz per step. The `diag` command's `freq` line shows whether replies
  land off-centre.
- **Board revision** shows in `status`, `diag` and Device Information.
- **Power-cycle after flashing.** With a debugger attached at boot, the
  firmware keeps EM1, and the watchdog pauses while the core is halted.

## OTA updates

1. In Simplicity Connect, connect to the device, choose **OTA Firmware**,
   pick the `.gbl` file, and select **Partial** and **Reliability**.
2. The board reboots into the AppLoader, takes the image and restarts.
3. CTUNE, board revision and the lifetime counters are kept across the update.

## Diagnostics

Use **nRF Toolbox → UART** (Nordic UART). It works alongside AndroidAPS on
the same phone. Type:

| Command | Output |
|---|---|
| `status` | Firmware, unit, uptime, battery, pump RSSI (last, 5 min, 15 min, 1 h), misses, BLE drops, lifetime summary |
| `log` | The whole RAM log (16 KB, a few hours) |
| `tail` | The newest 512 bytes of the log |
| `diag` | Lifetime counters, last crash, temperature, frequency offsets, wake-ups, heap and stack use |
| `mark <text>` | Stamps a note into the log |
| `clear` | Resets the rolling statistics |
| `verbose on/off` | Full radio detail and packet dumps (fills the log in minutes) |

Highlights:
- **Log timestamps** are `[h:mm:ss]` since boot. The `log` header prints the
  current uptime, and nRF Toolbox stamps that line with phone time, which
  anchors the rest.
- **Crash capture:** faults, failed asserts, hangs (watchdog) and stalled
  tasks are recorded with PC/LR and the task they happened in. The record is
  reported on the next boot and kept in flash.
- **Watchdog:** about 16 s. A supervisor task feeds it only while the
  periodic tasks are alive and no pump command has run longer than 5 minutes.
- **Lifetime counters** (flash, written once per boot): boots by reset cause,
  crashes by kind, and the last crash. They survive power-off.
- **Privacy:** the default log has no pump packet contents. Verbose dumps
  mask the pump serial (`a7 ** ** 93 …`).

Simplicity Connect can read the same status and log through the Debug Log
service, without the terminal commands. Full field-by-field reference:
[docs/diagnostics.md](docs/diagnostics.md).

## Security notes

- **The pump link is unencrypted**, like every RileyLink-compatible device:
  any app on the phone, or any nearby device while the board advertises, can
  reach the RileyLink service.
- **The board stops advertising while connected,** so nobody else can
  connect while AndroidAPS is in use. This is deliberate; keep it.
- **The first connection owns pump routing.** A later connection gets the
  log services only.
- **OTA is not authenticated yet.** While the board advertises, anyone in
  range could flash it. Signed GBL plus secure boot is planned before wider
  release.

## Open items

- Signed OTA images and secure boot.
- Mk2 bootloader with DFU-button (PA08) activation.
- No 868 MHz pump tested yet (verified with a HackRF only).
- MAX17048 ALRT# (PA10) not used yet.

## Repository layout

```
src/            application sources (mirrors the Studio project)
  aps/          RileyLink subg_rfspy protocol
  ble/          BLE event handling, Device Information override
  debug/        log, BLE/NUS readout, stats, diagnostics, version
  drivers/      rail (radio), fuel_gauge, indicator
  encoding/     4b6b, Manchester
project/        Studio project file (.slcp) and GATT database (.btconf)
tools/          build and analysis scripts
docs/           diagnostics reference; history/ has the 2026-09 dev-kit bring-up notes
```

Pump serial numbers are redacted throughout the repository ("pump-A" is the
main pump, "pump-B" the bench pump).

License: GPL-2.0-only for project sources. Silicon Labs SDK files keep their
own (Zlib) licence.
