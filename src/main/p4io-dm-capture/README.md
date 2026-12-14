# p4io-dm-capture

A capture tool for the DrumMania / GITADORA drum cabinet with a P4IO. It finds
the channel the drum pads and pedals talk on and records everything that comes
over it. Its output folder is meant to be handed to whoever (or whichever
agent) writes the real `dmio-p4io` implementation.

Status: tested only offline (unit tests plus simulated hardware under Wine, see
"Testing" below). **Not yet run on a real cabinet.**

## Why it exists

On the cabinet, JAMMA shows the panel buttons (test, service, coin, select)
but nothing from the pads or pedals. The most likely reason is that the drums
are not on JAMMA at all. GITADORA's drum board is an ACIO node (`J32D`; the
guitar one is `J33I`). It stays silent until it is enumerated and told to
start sending (command `0x0120`). After that it streams `0x012F` status frames
on its own. The open questions are which serial channel it sits on and how to
open that channel:

* one of the P4IO's SCI channels (serial tunneled over the P4IO USB bulk pipe),
  opened with `SCI_MNG_OPEN` (0x20) and a payload nobody has documented, or
* a PC COM port.

This tool tries all of them, initializes any ACIO node it finds, and then logs
every byte.

## Build

```
make dm-tools              # or: make build/bin/indep-32/p4io-dm-capture.exe
```

Output: `build/bin/indep-32/p4io-dm-capture.exe`. It is a single static exe
with no DLLs. A 64-bit build is also produced by the normal `make` and works
the same way.

## Running it on the cabinet

1. Copy the exe to the cabinet PC.
2. Close the game, `aciotest`, `vigem-dmio`, `midi-dmio` and anything else that
   uses the P4IO or a COM port.
3. **Power-cycle the cabinet IO** (or the whole cabinet). This puts the drum
   board back in its power-on state. If it was already initialized it still
   works: the tool listens first and logs what is already streaming.
4. Run `p4io-dm-capture.exe` from a `cmd` window (double-clicking also works;
   it waits for ENTER at the end).
5. Press ENTER. **Do not touch pads or pedals during the scan.** The scan takes
   about 1 minute, or up to about 2 if a SCI channel never answers. Progress
   lines are printed as plain text without clearing the screen.
6. When the dashboard appears, go through the inputs **in this order**,
   waiting about 3 seconds between inputs:
   hi-hat, snare, high tom, low tom, floor tom, left cymbal, right cymbal,
   bass pedal, left pedal (hi-hat pedal).
   Hit each one 5 times softly, then 5 times hard; for pedals, press and hold 2
   seconds, 3 times. A fixed order lets the data be mapped even if the channel
   names below turn out to be wrong.
7. Press `Q` (or ESC). The tool writes `summary.txt` and prints it.
8. Send back the **whole output folder** `dmcap-YYYYMMDD-HHMMSS\` (zip it).

The dashboard is drawn in place 5 times per second with
`WriteConsoleOutputCharacter`. The screen is never cleared, so it costs almost
nothing on a slow PC. Its last frame is also saved in `summary.txt`.

### Options

```
--out DIR           output directory (default dmcap-DATE-TIME)
--duration SEC      stop capture automatically after SEC seconds
--no-wait           do not wait for ENTER at start and end
--no-p4io           do not touch the P4IO at all (COM ports only)
--no-jamma          do not read JAMMA
--no-sci            do not scan P4IO SCI channels
--sci-ports LIST    SCI channels to scan, default 0,1,2,3
--sci-open HEX      only try this SCI_MNG_OPEN payload, e.g. "00 04"
--sci-no-reset      never send SCI_MNG_BREAK / reset bytes
--no-com            do not scan COM ports
--com LIST          only these COM ports, e.g. COM1,COM3
--bauds LIST        COM baud rates, default 115200,57600,38400,19200,9600
```

## What it does

1. **JAMMA** (always on, own thread at high priority): reads the P4IO JAMMA
   report as fast as the driver allows, which is usually several thousand
   reads per second. If the rate goes above 10k/s it yields the CPU between
   reads. It logs the baseline and **every report that differs from the
   previous one**.
2. **P4IO SCI scan.** For each channel 0–3 it tries 17 `SCI_MNG_OPEN`
   payloads, in this order:
   * nothing sent
   * `[port]`
   * `[port, code 4..0]` (an index into the 5 baud rates)
   * `[port, baud u32 LE]` for each of the 5 baud rates
   * `[port, baud u32 BE]` for each of the 5 baud rates

   After each one it probes the bus:
   * listen for 100 ms
   * send 16 × `AA` (ACIO nodes echo sync bytes)
   * send `ASSIGN_ADDRS`

   If it sees sync bytes or frames but no node answers, it does an
   aciodrv-style reset (525 zero bytes plus `SCI_MNG_BREAK` held for 1.45 s)
   and probes again. A channel that never answers a single transfer is skipped
   after about 1 s per payload. The SCI bulk commands use the tool's own
   overlapped handle with a 1 s timeout, so a wrong guess cannot hang it. If
   the driver refuses overlapped I/O, it falls back to p4iodrv.
3. **COM scan.** Every port in `HKLM\HARDWARE\DEVICEMAP\SERIALCOMM` is probed
   the same way at each baud rate.
4. **Node init** on every ACIO bus found:
   * `GET_VERSION`, then `START_UP`, on all nodes
   * `CLEAR`, then `0x0120`, on drum candidates (J32D/J33I or any unknown
     product, but not ICCA/ICCB/ICCC card readers)
5. **Capture** (one high-priority thread per bus). It starts in **STREAM**
   mode, where it just reads and waits for unsolicited `0x012F`.
   * If nothing comes within 700 ms, it switches to **POLL** mode and sends
     `0x012F` every 8 ms.
   * If the stream stalls for 1 s, it sends `0x0120` again.
   * A channel that returned bytes but no ACIO node is captured raw.

### How it avoids missing data

* Every byte read from a SCI channel or COM port is written to `sci.log` or
  `com.log` **before** any parsing. Only SCI polls that return nothing are
  compressed, into "idle xN" lines. Bytes the ACIO parser cannot place are
  counted as `junk` and are still in the raw log.
* Logs are written by a background thread from 16 MB swap buffers, so the
  capture threads never wait on the disk. If a buffer ever overflows, the lost
  byte count is reported under **LOG INTEGRITY** in `summary.txt`. It should
  be 0.
* Drum frames carry an 8-bit sequence number. Gaps and duplicates are counted
  per bus (`seq gaps`), together with the longest interval between two frames.
* JAMMA reports the longest gap between two reads and the shortest pulse it
  saw (in reads). A shortest pulse of 1 read means the pulses are about as
  short as the polling interval, so faster polling might show more. Look at
  the gap numbers next to it.

What it cannot see:

* a P4IO command other than SCI and JAMMA
* SCI channels above 3 (use `--sci-ports`)
* a USB device other than the P4IO

If nothing is found, check Device Manager for any other USB or COM device on
the cabinet.

## Output files

| file          | contents |
|---------------|----------|
| `summary.txt` | verdict, every scan probe and its result, per-channel stats, per-drum-channel min/max/onsets, pedal bit edges, JAMMA bit stats, log integrity, last dashboard frame |
| `session.log` | everything the tool did, in order, with timestamps (seconds since start) |
| `jamma.log`   | `t read_index j0 j1 j2 j3 \| xor0..3 \| +wNbM/-wNbM` for every changed report |
| `sci.log`     | every SCI command (open/break) and every SCI transfer with data: `t SCIn tx[..]=.. rx[..]=.. status=..` with the full raw response |
| `com.log`     | every byte written to or read from a COM port, plus UART error flags |
| `acio.log`    | every ACIO frame decoded on any channel (`OK`/`BAD` checksum), plus a `STAT` line every second |
| `drum.csv`    | one row per `0x012F` frame: `t_s,channel,addr,seq,seq_gap,high_tom,low_tom,snare,floor_tom,left_cymbal,right_cymbal,hihat,unk7,pedals,payload_hex` |

## Reading the result (for the next implementer)

Start with the `VERDICT` and `SCAN RESULTS` sections of `summary.txt`.

* **`DRUM DATA FOUND ... on P4IO-SCIn (open: X)`**: the channel and the
  `SCI_MNG_OPEN` payload `X` are what `dmio-p4io` has to use. The init
  sequence is in `bus.c` (`bus_probe`, `bus_init_nodes`, `bus_capture_thread`)
  and works as a reference. Check `drum.csv` against the hit order above to
  confirm the channel mapping.
* **`ACIO nodes` but no 0x012F**: the node is there but needs something else.
  `acio.log` shows what it answered to `START_UP`, `CLEAR` and `0x0120` (frame
  types table). Look at its product code and version.
* **`0xAA sync` / `ACIO frame(s)` without nodes, or `bytes (not ACIO)`**:
  something is connected but at the wrong rate or framing. Look at the raw
  bytes in `sci.log` / `com.log` for that probe.
* **`nothing` everywhere, with SCI `status!=0`**: the P4IO answers, but the
  channel is not open. None of the 17 open payloads worked, see "Unknowns".
* **`NO ANSWER (tmo)`**: the P4IO did not answer SCI_UPDATE on that channel
  at all.
* **JAMMA bits change when pads are hit**: the drums are on JAMMA after all.
  `jamma.log` has the exact bits and timings.

## Known protocol (what the tool assumes)

* **SCI transfer** (from spice2x's DDR P4IO emulation, which emulates the
  device side):
  * request `SCI_UPDATE` (0x21): `[port, tx bytes...]`
  * response: `[port, status, rx bytes...]`, at most 58 rx bytes per transfer

  DDR keeps its card readers on SCI port 0.
* **ACIO frame**: `AA` then, with `AA`/`FF` escaped as `FF ~b`:
  `addr code_hi code_lo seq nbytes payload checksum`, where checksum = 8-bit
  sum. Responses have `addr | 0x80`.
* **J32D** (from spice2x `games/gitadora/j32d.cpp`; there it sits on COM1 for
  arena-model cabinets):
  * init: `GET_VERSION` (product `J32D`), `START_UP`, `CLEAR`, `0x0120`
  * after that: unsolicited `0x012F` frames with a 17-byte payload: 8 ×
    big-endian u16 (high_tom, low_tom, snare, floor_tom, left_cymbal,
    right_cymbal, hihat, unk7) plus a pedal byte (bit 0 bass, bit 1 left
    pedal).
  * the pad value is `BE16 >> 2`, 10 bits (spice's
    `((v&0x3f)<<10)|((v&0x3c0)>>6)` stored little-endian is the same thing).
* On the real cabinet the game reaches its drum hardware through libextio
  `gfdm_unit_*`, which sits on the libdevice `p4io_sci_*` / `devsci_*`
  exports. `p4io_sci_setparam` maps 9600 / 19200 / 38400 / 57600 / 115200
  (see `../dmio-p4io/README.md`).

## What the game expects from the drum unit (target for dmio-p4io)

spice2x fakes the non-arena drums one layer above the wire, in libextio's
`gfdm_unit_*` (`src/spice2x/misc/extdev.cpp`). That says nothing about the
bytes on the serial line, but it does show what the game reads once the unit
has decoded them.

`gfdm_unit_get_input(device)` returns a bitfield. For DrumMania, spice2x
returns 0 for `device == 1` and these bits otherwise:

| input        | bit       | `drum.csv` column |
|--------------|-----------|-------------------|
| hi-hat       | `0x20`    | `hihat`           |
| snare        | `0x40`    | `snare`           |
| high tom     | `0x80`    | `high_tom`        |
| low tom      | `0x100`   | `low_tom`         |
| right cymbal | `0x200`   | `right_cymbal`    |
| bass pedal   | `0x800`   | pedals bit 0      |
| left cymbal  | `0x4000`  | `left_cymbal`     |
| left pedal   | `0x8000`  | pedals bit 1      |
| floor tom    | `0x10000` | `floor_tom`       |

The `drum.csv` column names come from spice2x's J32D emulation. Confirm
them on the cabinet with the fixed hit order from "Running it on the
cabinet".

Other `gfdm_unit_*` exports that spice2x implements:

* `gfdm_unit_get_dm_attack_border_value(unit, int out[7])`: one hit
  threshold per pad. spice2x returns `0x50` for all 7. A hit is a pad value
  crossing its threshold, so the scale of the `drum.csv` values (`BE16 >> 2`,
  0–1023) compared with these thresholds is worth checking on real data.
* `gfdm_unit_get_stream_errorcount`, next to `gfdm_unit_get_errorcount`.
  This fits a unit that streams its status on its own (`0x012F` after
  `0x0120`), which is what the capture tool expects.
* `gfdm_unit_get_status` (spice2x: 1), `gfdm_unit_get_version` (spice2x:
  `"DUMMY"` followed by version bytes 4.2.0) and `gfdm_unit_reset`.

On the JAMMA side, spice2x's `device_get_input` for GITADORA only produces
test (`0x2`), service (`0x8`), coin (`0x10`) and guitar player 2 buttons. That
fits the cabinet behaviour (panel on JAMMA, drums elsewhere).

## Unknowns, and what to do if the scan finds nothing

* The exact `SCI_MNG_OPEN` (0x20) payload, and what `SCI_MNG_BREAK` (0x24)
  takes. To pin them down, disassemble `p4io_sci_boot`, `p4io_sci_setparam`,
  `p4io_sci_puts` and `p4io_sci_gets` in `libdevice.dll` (e.g. with rizin, as
  in `../dmio-p4io/AGENT_CONTEXT.md`). Look for the bytes they put after the
  `0x20` / `0x21` / `0x24` command and which port index libextio passes. Then
  run:

  ```
  p4io-dm-capture.exe --no-com --sci-ports N --sci-open "NN NN ..."
  ```

* Which SCI port or COM port is used, and the baud rate. The scan covers SCI
  0–3, every COM port, and the 5 rates `p4io_sci_setparam` knows.
* Whether the real node streams `0x012F` by itself (as spice2x emulates) or
  has to be polled. The tool handles both and logs which one happened.

## Testing done (offline only)

* Unit test of the ACIO encoder/parser:
  * escaping round trip
  * J32D frames built with spice2x's encoding decode back to the original
    values
  * missing SOF, junk bytes, bad checksum, truncation, broadcast frames
* Simulation with a fake p4iodrv under Wine:
  * the J32D node sits on SCI0 and opens only with `[00 04]`
  * SCI1 never opens, SCI2 returns empty answers, SCI3 never answers
  * hits and pedal presses are streamed at 1 kHz

  Results:
  * found the drums on SCI0 with the right payload
  * 0 sequence gaps, every hit and pedal edge counted
  * a one-read JAMMA glitch was caught
  * 0 dropped log bytes
* A fake J32D on an emulated COM port at 500 frames/s: found at 115200 baud,
  4284 frames, 0 gaps.
* No hardware attached: exits cleanly and writes a summary that says nothing
  was found.
