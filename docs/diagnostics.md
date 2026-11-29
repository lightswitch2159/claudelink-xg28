# SL-OL diagnostics reference

How to read a unit's status, log and crash history from a phone, and what each
field means. The summary is in the [README](../README.md#diagnostics).

## Reading it

**nRF Toolbox → UART** (Nordic UART Service). Connect to the board and type a
command. This works while AndroidAPS is connected, because both apps share
the phone's single link to the board. Output can be saved or shared from the
app; nRF Logger keeps the session as text.

**Simplicity Connect → Debug Log service** (`d6d7f835-…`):

| Characteristic | UUID start | Use |
|---|---|---|
| Status | `67723774` | Read: same text as `status` |
| Log Tail | `693F0286` | Read: newest 512 bytes of the log |
| Log Page Select | `18994F5C` | Write a page number: 0 = newest. Writing 0 also freezes a snapshot for paging |
| Log Page | `60922969` | Read: the selected 512-byte page |

Never bond or pair with the board. Bonding would apply to the link
AndroidAPS uses, and nothing here needs it.

## Commands (Nordic UART)

| Command | Effect |
|---|---|
| `status` | Status summary (below) |
| `log` | Streams the whole RAM log, oldest first, between `--- log start, now [h:mm:ss] ---` and `--- log end ---` |
| `tail` | Newest 512 bytes of the log |
| `diag` | Full diagnostics report (below) |
| `mark <text>` | Writes `MARK: <text>` into the log. Use it when something goes wrong, then pull the log |
| `clear` | Resets the rolling pump and BLE statistics. Lifetime counters are not affected |
| `verbose on` / `verbose off` | Adds radio summaries and packet dumps with the serial masked. Fills the 16 KB log in minutes; resets to off at reboot |
| `find`, `find 60`, `find stop` | Find-my-device sound with the LED cycling colours: 20 s by default, up to 120 s, or stop now |
| `help` | Command list |

A new command stops a stream that's still running.

Replies are held while a pump exchange is in progress (pump first): a long
reply streamed over Bluetooth would otherwise compete with the pump's reply
for the shared radio. Usually this is under a second; during a wake-up it can
be up to about 30 s.

## `status`

```
fw 0.9.0-b1 (Nov 28 2026 22:41:00)
unit 6D4CCB Mk2, CTUNE 56
boot 3 (software), up 2d 04:12:55
battery 79%, 4026 mV, BLE connected
radio: 916.664 MHz
pump last: -46 dBm, 40s ago
pump 5m: avg -46 (-49..-44), 24 ok, 0 miss
pump 15m: avg -46 (-50..-42), 75 ok, 1 miss
pump 1h: avg -47 (-55..-40), 300 ok, 2 miss
BLE drops: 4, last: phone disconnected, 37m ago
life: 41 boots, 1 crash, 2 brownout; 24.5 C
last crash: assert in aps, boot 38, pc 0x0801ABCD
log 16384 B kept, pages 0-31
```

| Line | Meaning |
|---|---|
| `fw` | Firmware version and build time |
| `unit` | Last 3 bytes of the chip's EUI-64, which also end its Bluetooth address; board revision; CTUNE in use (`(per-board)` when a per-board override is set, otherwise the revision default). `diag` also says whether the revision was provisioned |
| `boot` | Boot number since the RAM log last started empty (power-on), the reset cause of this boot, and uptime |
| `battery` | Fuel gauge reading and whether a BLE client is connected |
| `radio` | Frequency AndroidAPS tuned to (916.x or 868.x) |
| `pump last` | RSSI of the most recent pump reply and its age. `N miss since` means replies have stopped |
| `pump 5m/15m/1h` | Reply RSSI average and range, replies (`ok`) and timeouts (`miss`). Aborted listens are not counted. `partial` means the window holds more than the 512 kept exchanges |
| `BLE drops` | Link closures since boot and the last reason (table below) |
| `life` | Lifetime boots, crashes and brownouts (from flash), plus chip temperature |
| `last crash` | Most recent crash ever recorded (see `diag`) |
| `log` | Bytes kept in the RAM log and the page range for Simplicity Connect |

**BLE drop reasons**

| Text | Meaning |
|---|---|
| phone disconnected | The phone closed the link on purpose |
| signal lost | Supervision timeout: out of range or blocked. Several in a row point to a range problem |
| phone stopped responding | Link-layer timeout mid-procedure |
| phone Bluetooth off | Bluetooth was turned off on the phone |
| phone out of resources | The phone ran out of connection slots |
| board disconnected | The board closed the link (for example for OTA) |
| connect failed, pairing failed, encryption error, unsupported feature, link timing error | Rare protocol-level failures |
| code 0x…. | Any other Silicon Labs status code |

## `diag`

```
fw 0.9.0-b1, unit 6D4CCB Mk2
lifetime: 41 boots = 3 power-on, 2 brownout, 0 watchdog, 0 lockup, 35 software, 1 pin, 0 other
crashes: 0 fault, 1 assert, 0 hang, 0 stall
last crash: assert in aps, boot 38, 1234s up
  pc 0x0801ABCD lr 0x0801AB91 xpsr 0x61000000
  cfsr 0x00000000 hfsr 0x80000000 bfar 0xE000ED38
temp 24.5 C
freq 1h: 300 replies, sweep avg -2.5 kHz, 80% at centre, afc avg 12
wake-ups: 12 ok, 1 failed, last ok
heap: 10240 B free of 32768, peak use 24000
stack unused (B): aps 1100/2048 fuel gauge … indicator … nus … diag …
```

- **Reset causes:** `software` includes OTA reboots and the reset that follows
  a recorded crash, so read it together with `crashes`.
- **Crash kinds:**
  - `fault`: HardFault, BusFault, UsageFault or an MPU fault.
  - `assert`: an SDK `app_assert()` failed. It executes BKPT, which becomes a
    HardFault with `hfsr` bit 31 (DEBUGEVT) set.
  - `hang`: the watchdog's early warning fired. `pc` shows where the code was
    stuck.
  - `stall`: the supervisor found a task dead and let the watchdog reset.
    The task is named after the comma.
- **Decoding `pc`/`lr`:** run
  `arm-none-eabi-addr2line -f -e orangelink_xg28.out 0x0801ABCD` against the
  `.out` from the same firmware version.
- **`freq 1h`:** where in the receive sweep pump replies were caught, plus the
  radio's own AFC estimate (raw synth units). A well-tuned board catches most
  replies at the centre. If replies consistently land on one side, CTUNE is
  off for that board.
- **Stacks:** bytes never touched since boot, out of the stack size. Values
  near 0 mean a stack is close to overflowing.

## The log

- Each line is stamped `[h:mm:ss]` with uptime. The `log` header gives the
  board's uptime at the moment it was sent, and the terminal app stamps that
  line with phone time. So:
  real time of a line = header's phone time − (header uptime − line uptime).
- `=== boot N, reset: … ===` marks each boot. The RAM log survives warm resets
  (watchdog, crash, OTA) but not power-off. Lifetime counters and the last
  crash are kept in flash and survive power-off.
- Default lines, one per pump exchange:
  `pump 8d: ok -46 dBm`, `pump 5d wake: NO REPLY (25000 ms)`.
  The two hex digits are the Medtronic opcode.
- `diag:` lines at boot report the unit, the lifetime boot count, and a
  `LAST BOOT ENDED IN …` line if the previous boot crashed.
- The fuel gauge is logged when the percentage changes, or every 15 minutes.
  Gauge alerts appear as `fuel gauge: ALERT …` (charge at 10 %, cell below
  3.40 V), and a gauge restart as `gauge reset, reconfiguring`.
- Nothing in the default log identifies the pump. Verbose dumps show
  `a7 ** ** NN …`, keeping only the serial's last two digits.

## Watchdog

WDOG0 runs on the 1 kHz ULFRCO, including in EM2, with a timeout of about
16 s and an early warning at about 12 s. The `diag` supervisor task feeds it
every 4 s, but only if all of these hold:

- The fuel gauge task reported in within the last 20 minutes (it wakes on gauge alerts, with a 15-minute backstop read).
- The indicator task reported in within the last 100 s.
- The APS task hasn't been inside one host command for more than 300 s.
  Indefinite listens (timeout 0) are exempt.

The watchdog pauses while a debugger has the core halted.
