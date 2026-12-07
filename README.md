# Arbiter for a shared radio

One radio, several programs (Subspace, fldigi, VarAC with its modem) through
flrig. The Arbiter is a small helper that lets one of them have the radio at
a time.

This is the study line (branch `study-ask-grant`). It has one method only,
described here.

## The one rule

One program has the radio at a time, by permission. Whatever is already
transmitting finishes. The Arbiter never keys the radio itself.

## What it does, in plain words

1. Subspace and fldigi-subspace ask the Arbiter before they transmit, and wait inside the program for the grant. The message or text is kept; it goes out when the grant comes.
2. VarAC reaches its modem (VARA, or another modem that speaks VARA's interface) through the Arbiter: VarAC connects to the Arbiter on the modem's usual ports, and the Arbiter connects on to the modem, which is moved to other ports. This is "the layer".
3. While another program has the radio, VarAC is told the channel is busy and the modem is told not to answer callers. Anything VarAC starts in that time (a connect, a CQ, a broadcast, a tune) waits in the Arbiter and goes to the modem afterwards.
4. A program is granted only after the modem has confirmed that it will not answer a caller. If the modem began an answer first, the modem has the radio and the program waits.
5. While the modem transmits or a link is open, Subspace and fldigi wait for their grant.
6. After a Subspace message that expects a reply, Subspace keeps the radio for the reply: nobody here transmits, but the modem listens again and may answer a caller.
7. Should the modem key although it was told not to listen, the Arbiter keeps its key and un-key lines back from VarAC, so VarAC does not touch a radio another program has. It says so in the log as a fault.
8. A Subspace or fldigi that cannot ask is shown as a FAULT in the window and the log. It is not held: it transmits unchecked. The others still wait while it transmits, because its transmitting is seen.
9. The operator always wins: the window has a Release button per program (grants a waiting program at once, or frees a held VarAC), and an "Enable Arb" box per program to take it out altogether.
10. The dial is never touched, only logged, with the program that moved it when that is known.
11. Close the Arbiter and Subspace and fldigi work as without it (their asking runs out in 15 s and 3 s). VarAC has no modem until the Arbiter runs again.

## Install

- Windows: run `Arbiter_<version>_win64.exe`. It installs for the current user, no administrator rights.
- Linux (Debian, Ubuntu, Mint): `sudo apt install ./arbiter_<version>_amd64.deb`.
- The Arbiter itself needs no settings. The other programs need these, once:
  - Subspace (build 533 or later): Settings > Reporting: TCP API enabled, "Accept TCP Requests" ticked, TCP max connections at least one more than you use now. The Arbiter says so in its window if it is refused.
  - fldigi-subspace (4.2.13-WM8Q-6 or later): nothing; its XML-RPC server is always on (Configure > Misc > TCP-IP sessions > XML, 127.0.0.1, port 7362).
  - The modem: move it to command port 8310 (data 8311) and KISS port 8110, with KISS enabled. VarAC keeps 8300 / 8301 and 8100, which the Arbiter now answers.
  - VarAC: it must not start the modem itself (when it does, it first writes its own ports into the modem's settings). In VarAC's settings file, with VarAC closed: `VarahfLaunchOnModemConnect=OFF`. Each Save in VarAC's settings also writes VarAC's ports into the VARA.ini beside VarAC's VARA path: CAT Watch's Check setup makes a decoy folder for that path. Start the modem and the Arbiter before VarAC.
  - VarAC keys the radio through flrig: PTT control FLRig, port 12345.
  - VarAC: in the same file, under `[RIG_CONTROL]`, set `SafetyPTTOffEveryMinute=OFF`. ON, VarAC un-keys the radio once a minute, cutting off whichever program is transmitting.
  - flrig: the Arbiter talks to port 12345 like every other program. With CAT Watch in the set, CAT Watch has 12345 and flrig is moved to 12346 (flrig: Config > Setup > Server > Xmlrpc port, then close flrig and start it again). Without CAT Watch flrig stays on 12345.

The window's Setup button shows the same list with this PC's own files.

## Run

Start it from the menu. The window shows one row per program: connection,
state (RX, TX, Waiting, or TX Disabled for a held VarAC), the reason, an
Enable box and a Release button; below, flrig's PTT and dial and the
transcript. Close the window to stop.

One Arbiter per PC: a second copy says "Arbiter is already running (pid N)"
and closes without touching anything.

Command line: `arbiter --console` (no window), `arbiter --ini <file>`,
`arbiter --write-ini <file>` (writes the documented defaults to edit from).

Log file: `%LOCALAPPDATA%\Arbiter\arbiter.log` on Windows,
`~/.local/share/Arbiter/arbiter.log` on Linux. Settings, only if you create
one: `%LOCALAPPDATA%\Arbiter\arbiter.ini` or `~/.config/arbiter.ini`.

## Settings (only for exceptions)

Every number is named in the ini template with its basis, measured or
chosen. The ones that matter:

| Setting | Default | Why |
|---|---|---|
| layer_port / layer_kiss_port | 8300 / 8100 | where VarAC connects (the modem's usual ports) |
| layer_vara_port / layer_vara_kiss_port | 8310 / 8110 | where the modem is moved to |
| layer_confirm_wait_s | 5 | no confirmation from the modem in this time: the program is not granted, and the log and window say so (chosen: twice the slowest confirmation seen, 2.6 s) |
| xarantine_tx_hold | off | on ONLY when the modem is Xarantine with its hold command: the Arbiter then sends `TXHOLD ON` with every `LISTEN OFF` and `TXHOLD OFF` at the release, and Xarantine starts nothing and plays nothing while held, also not from its own tune button. Off with VARA, which does not know the command; a modem that answers `WRONG` is told so once in the log and not sent it again |
| vara_burst_hold_s | 12 | the modem keeps the radio this long after a burst, so the gaps inside a link do not hand the radio away (measured up to 11.5 s) |
| subspace_frame_gap_s | 2.5 | a Subspace message is still running this long after PTT drops between frames (measured 1.2 to 1.6 s) |
| unkey_claim_s | 3 | a program that reported transmitting this recently still owns the keyed radio |
| unknown_guard_s | 15 | keying no program claims counts as busy this long after the unkey |
| poll_ms | 200 | how often flrig and fldigi are asked |

`[holds]` turns a program's part on or off (the same as the "Enable Arb" box).

A settings file written for an older Arbiter may still hold keys of the hold
method (`lever`, `log_path`, `db_path`, `unkey_block_*`, `renew_s`, and
`subspace` / `fldigi` under `[ask]`). They are not read; the log names each
one at start-up.

## Known limits

- A program that cannot ask is not stopped (item 8). The remedy is the right build of it; for Subspace: build 533 or later, with "Accept TCP Requests" ticked in its Settings > Reporting (with that box off Subspace answers no request, and the Arbiter takes it for a Subspace that cannot ask).
- Keying that bypasses flrig and the layer (VOX, a separate PTT line, a modem that keys the radio by itself) is not seen.
- A program outside this set that keys through flrig is logged ("radio keyed, program unknown") and the others wait, but it is not stopped.
- With the Arbiter closed, Subspace and fldigi transmit unasked and VarAC has no modem.
- The confirmation of item 4 rests on the modem reporting in the order things happen. That is read from XARA's source; for VARA it is assumed.
- An Arbiter before 1.0.12 that was killed while it held fldigi receive-only left a file `fldigi_held.flag` beside the log. This Arbiter never makes one, but if it finds one at start-up it puts fldigi back to transmit first.

## For developers

- `src/` is the program (C++20, Qt 6: Core, Network, Widgets). `cmake -B build && cmake --build build`.
- `tests/scenarios.py` is the bench: fakes of flrig, fldigi, Subspace, VarAC and the modem. `ARBITER_BIN=build/arbiter python3 tests/scenarios.py` runs it against the program; a number or two after it runs only those.
- Packaging: `packaging/build-deb.sh <version>`; Windows: `installer/arbiter.iss` from `build/Arbiter/`, as the workflows do.
