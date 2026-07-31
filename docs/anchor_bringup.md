# Anchor bring-up — flashing, link enumeration, CONFIG -> heartbeat round trip

Operator-facing bring-up note for the **anchor role/target** (`anchor_firmware/`,
UWB-368, ADR-049). The "why this design" writeup is
`docs/adr/0049-anchor-pi-gateway-dwm1001-firmware.md` and
`contracts/anchor-link/README.md` (both in the `FUNDAMENTALS_SPORTS` repo); this
doc is the "how do I actually verify it on hardware" checklist, in the same spirit
as `docs/ota.md` for the tag.

**Scope note (UWB-368):** this covers the anchor skeleton — DW1000 bring-up, the
anchor-link byte-stream link, CONFIG decode, and the STATUS/heartbeat round trip.
It does **not** cover the coordinator/scheduler (UWB-370) or TDoA passive-RX
timestamping — neither is wired into `anchor_firmware/` yet. No physical DWM1001-DEV
board was available to exercise any of the steps below as part of implementing this
ticket — **everything past "Build" is build-verified only** (`west build` succeeded;
`west twister` passed); treat every hardware step as **unverified until run on a
real board**.

**Update (UWB-369):** the DS-TWR *tracking responder* exchange (`drivers/dw1000/
ds_twr_responder.c`) is now wired into `anchor_firmware/src/main.c`'s main loop --
when the last-applied CONFIG selects `positioning_mode = ds_twr` with an active
session, each loop iteration runs one `ds_twr_responder_run_once()` attempt and, on
a completed round, sends a real `REPORT_DS_TWR` up to the Pi. Still no physical
board / no real DS-TWR initiator (tag) to exchange with -- this remains
build/ztest-verified only (`tests/ds_twr_responder/`, `tests/track_codec/`); see
`drivers/dw1000/ds_twr_responder.h`'s "On-hardware bring-up" section for the
two-board checklist to run once hardware is available.

**Update (UWB-381):** the Phase-1 anchor calibration ranging role
(`anchor_firmware/src/ds_twr_calibration.c`, ADR-001 Phase-1, ADR-0042,
contracts/anchor-link v0.3 `CONFIG.phase`) is now wired into the main loop
alongside UWB-369's tracking dispatch (mutually exclusive -- a phase is either
tracking or calibration). When the last-applied CONFIG selects
`phase = ANCHOR_LINK_PHASE_CALIBRATION`, each loop iteration either initiates an
anchor<->anchor DS-TWR exchange in this anchor's round-robin turn or responds to
a peer-anchor/reference-tag POLL, computing a range either way and reporting it
on the unchanged `REPORT_DS_TWR`. Antenna delay is suppressed (both DW1000
registers programmed with 0) while calibration is active. Still no physical
board / no multi-anchor constellation to exchange with -- this remains
build/ztest-verified only (`tests/ds_twr_calibration/`); see
`anchor_firmware/src/ds_twr_calibration.h`'s "On-hardware bring-up" section for
the multi-board checklist to run once hardware is available.

---

## 0. Hardware/architecture note — why UART0, not a native USB device stack

ADR-049 §2 describes the Pi<->nRF link as "USB CDC-ACM (Zephyr USB device
stack)". Checked against this repo's pinned NCS v2.7.0 / Zephyr 3.6.x tree while
implementing this ticket: **the nRF52832 has no native USB peripheral** — there is
no `zephyr,udc` node anywhere in `zephyr/dts/arm/nordic/nrf52832*.dtsi` or the
`nrf52dk_nrf52832` board files, so `CONFIG_USB_DEVICE_STACK`/`CONFIG_USB_CDC_ACM`
have no backing driver on this SoC and cannot be enabled.

What actually makes an anchor enumerate as `/dev/ttyACM*` on the Pi is the
**DWM1001-DEV's (and, identically, the `nrf52dk_nrf52832` stand-in board's) onboard
SEGGER debug-probe**: the same interface MCU that provides SWD flashing also
bridges the target nRF52832's physical **UART0** peripheral to a genuine CDC-ACM
enumeration over its own USB connection — this repo's tag app already documents
and relies on exactly this path (`README.md` "Viewing logs" -> "UART (USB CDC on
nrf52dk): `screen /dev/ttyACM0`"). `anchor_firmware/` reuses that same UART0<->
`/dev/ttyACM0` path, but instead of a human-readable log console, UART0 carries the
binary `contracts/anchor-link` framed protocol directly — `CONFIG_UART_CONSOLE=n`
and `CONFIG_LOG_BACKEND_UART=n` (`prj.conf`) keep both the shell console and the
log backend off UART0 so nothing else interleaves onto that byte stream; human logs
go to RTT instead (`CONFIG_LOG_BACKEND_RTT=y`).

Net effect: the **outcome** ADR-049 and this ticket's acceptance criteria actually
need — the anchor enumerating as `/dev/ttyACM*` and carrying the anchor-link
protocol — is achieved. The mechanism achieving it is the board's UART0, bridged by
the onboard debug probe, not a native USB device stack on the nRF52832 itself. If a
future revision needs the nRF52832 to own a real USB connection independent of a
debug probe (e.g. a production carrier board without an onboard SEGGER chip), that
is a hardware change this SoC cannot support, and would need an nRF52840/833/820
class chip instead.

---

## 1. Build

```sh
west build -b nrf52dk_nrf52832 anchor_firmware
```

No `--sysbuild`/MCUboot for the anchor target (unlike the tag app) — anchor OTA is
explicitly deferred (ADR-049 §5); this is a plain Zephyr app build, same shape as
every `samples/<x>` app in this repo. Verified locally against the pinned NCS
v2.7.0 workspace as part of implementing this ticket (see the PR for the exact
`west build` output). CI builds this target on every push/PR (`west-build-anchor`
job, `.github/workflows/build.yml`).

Key output: `build/zephyr/zephyr.hex` (plain, unsigned — flash directly, no
MCUboot/bootloader image involved for this target).

## 2. Flash

```sh
west flash
```

Uses J-Link by default on `nrf52dk_nrf52832`/DWM1001-DEV, same as the tag app.

## 3. Confirm RTT logging comes up

```sh
JLinkRTTViewerExe        # GUI, select "RTT channel 0"
# or
west debug --runner jlink
```

Expect a boot banner similar to:

```
UWB Anchor Firmware starting -- board: nrf52dk_nrf52832, version: 0.1.0, built: ...
DW1000 configured OK
anchor-link UART transport up on UART_0
```

If `dw1000_configure failed` appears instead, the health-flags byte in every
STATUS/heartbeat frame will have `DW1000_OK` clear (see step 5) — check DW1000
wiring/power before proceeding.

## 4. Confirm `/dev/ttyACM*` enumeration on the Pi (or a laptop for bench testing)

Plug the DWM1001-DEV's USB cable into the host. It should enumerate as a new
`/dev/ttyACM<N>` device (Linux) — check with:

```sh
ls -l /dev/ttyACM*
dmesg | tail -20   # confirms the new tty node and which one is new
```

**Do not open this port with a serial terminal like `screen`/`minicom` and expect
readable text** — see §0 above: this is the binary anchor-link byte stream, not a
log console. Sending arbitrary keystrokes into it is harmless (the anchor-link
receiver resynchronises on the frame magic and discards anything that doesn't
parse as a valid frame, per `contracts/anchor-link/README.md`'s resync convention)
but will not produce readable output.

## 5. CONFIG -> heartbeat round trip

Without the Pi-side reader (UWB-371, built in parallel — not yet available), drive
this from a laptop with Python and `pyserial`:

```python
import serial, struct, time

MAGIC = b"ALNK"
PORT = "/dev/ttyACM0"   # adjust to what `dmesg`/`ls /dev/ttyACM*` showed

def crc16_ccitt(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc

def encode_frame(msg_type: int, payload: bytes) -> bytes:
    header = MAGIC + bytes([0, 2, msg_type, 0]) + struct.pack("<H", len(payload))
    body = header + payload
    return body + struct.pack("<H", crc16_ccitt(body))

# CONFIG: tdoa mode, responder role, own_anchor_addr=7, no clock-master,
# no active session, slot 0 of 24, 500us slots, 50us guard, antenna_delay=16450.
config_payload = (
    struct.pack("<BBH", 0, 0, 7)      # positioning_mode, role, own_anchor_addr
    + bytes([0])                       # flags (no CLOCK_MASTER)
    + bytes(16)                        # session_id (all-zero = no session)
    + struct.pack("<BBHHH", 0, 24, 500, 50, 16450)
)

with serial.Serial(PORT, baudrate=115200, timeout=2) as ser:
    ser.write(encode_frame(0x10, config_payload))   # ANCHOR_LINK_MSG_CONFIG
    time.sleep(1.5)                                  # > CONFIG_ANCHOR_LINK_HEARTBEAT_INTERVAL_MS
    raw = ser.read(256)
    print(raw.hex())
```

Cross-check the received bytes against `contracts/anchor-link/validate.py`
(`decode_frame()` / `decode_status()`) rather than hand-parsing — same reference
implementation `tests/anchor_link_codec/`'s golden fixtures were generated from.

Expected behaviour:

- The RTT log shows `CONFIG applied: mode=0 role=0 own_addr=0x0007 ...` shortly
  after the CONFIG bytes are sent.
- A `STATUS` (`msg_type = 0x20`) frame arrives roughly once per
  `CONFIG_ANCHOR_LINK_HEARTBEAT_INTERVAL_MS` (default 1000 ms; `anchor_firmware/
  Kconfig`), whether or not a CONFIG frame was ever sent — the heartbeat is
  unconditional.
- Before any CONFIG is applied, `STATUS.health_flags` has at most
  `ANCHOR_LINK_HEALTH_FLAG_DW1000_OK` set (if DW1000 bring-up succeeded); after a
  valid CONFIG with an all-zero `session_id`, `ANTENNA_DELAY_SET` also sets, but
  `SESSION_ACTIVE` stays clear; a CONFIG with a non-zero `session_id` also sets
  `SESSION_ACTIVE`. `POSITIONING_ACTIVE` sets only once a CONFIG with
  `positioning_mode = ds_twr` and an active `session_id` has been applied
  (UWB-369) — TDoA passive-RX still never sets it (UWB-370).

## 6. What this does NOT prove

- No real DS-TWR exchange against another board, and no TDoA timestamping at all.
  `REPORT_DS_TWR` (UWB-369) is now built from a real `ds_twr_responder_run_once()`
  result and sent from `anchor_firmware/src/main.c`'s loop, but only ever exercised
  against the mocked deca_driver (`tests/ds_twr_responder/`) — no physical board, no
  real DS-TWR initiator (tag) to range against. `REPORT_TDOA`'s encoder
  (`anchor_link_codec_encode_report_tdoa()`) exists and is byte-exact tested
  (`tests/anchor_link_codec/`) but nothing in the main loop calls it yet (UWB-370).
- No provisioning-time nRF flashing procedure (ADR-049 §5, deferred) — this note
  only covers a manual `west flash` bench cycle.
- No sustained-load USB reliability check ("USB proves unreliable under sustained
  load" is ADR-049's stated revisit trigger for falling back to framed UART over
  GPIO) — not exercised here.
