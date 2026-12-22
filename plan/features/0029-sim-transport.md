# 0029 — Simulator transport (CHESTER FDK on native_sim)

- **Status:** In progress (approved 2026-12-22, Hynek Moravec)
- **Milestone:** M?
- **Author:** Hynek Moravec (draft by Claude)
- **Related ADRs:** ADR-0079 (ConsoleSession / transports), ADR-0031 (session worker), ADR-0004 (backend Qt modules); decisions ADR-0208 – ADR-0214
- **Depends on:** CHESTER FDK simulator (chester/fdk branch `hynek-simul`, MR !7)

## Context

The CHESTER FDK now runs on `native_sim` (a Linux process) with emulated modules, LTE and LoRaWAN
(fdk `docs/simulator.md`). Today its shell and log share the process stdout. Developers and the
Application team want the same console they use on a real device — terminal + separate log,
history, completion, MCP — against a simulated CHESTER, without a J-Link and without hardware.

## Goals / Non-goals

Goals
- A third console transport, **Sim**, next to J-Link and BLE: a TCP connection to a running
  FDK simulator, with the terminal channel and the log channel kept apart (as RTT buffers 0 / 1).
- Same console UX: history, completion (command tree), shell prompt detection, console file log,
  MCP tools (send command, read log).
- Optional: start the simulator process from the app (path to `zephyr.exe`, scenario).

Non-goals
- Flashing, erase, recover, UICR, VTref — no Operations capability.
- Emulating J-Link/RTT memory (no fake JLinkARM library).
- Simulator hardware control (`sim` shell, scenarios) beyond what the shell already offers;
  that stays in the FDK `tools/sim` MCP server.

## User experience

- Device picker: a new group **Simulator** with "Connect to simulator…" (host, port; default
  `127.0.0.1:<port>`), remembered like BLE devices. Display name `Simulator 127.0.0.1:4242`.
- Console page as for J-Link: terminal + log panes; Reset button = simulated reset (see Design).
- Connection lost (simulator exited): standard Disconnected state, auto-reconnect as J-Link.

## CLI

`hwio console --sim HOST:PORT` (and the same for `hwio command`, MCP serve). English output,
exit codes as for J-Link console. Name to be confirmed (decision 2).

## Design

Wire protocol (FDK side, new): the simulator listens on `--console-port N` (TCP, localhost only).
Frames: `kind (1 B) | length (2 B LE) | data`, the format already used by the FDK split-mode link.
- `T` terminal data (both directions) — Zephyr shell backend in the sim
- `L` log data (sim → client) — Zephyr log backend in the sim
- `R` reset request (client → sim): `sys_reboot` in the simulated process (warm reboot, keeps flash file)
- `H` hello (sim → client): protocol version, board, firmware name/version (feeds FirmwareIdentity)

Monitor side:
- `libs/hw/sim/` — `SimLink` (QTcpSocket, frame codec, bounded rx/tx buffers), no vendor code.
- `libs/device/` — `SimSession : ConsoleSession`; `Transport::Sim`;
  capabilities `Reset | LogChannel`. Worker: own QThread owning the socket (as ADR-0031), or the
  owner thread with Qt event loop (decision 3).
- Line assembly, prompt detection, command tree learning reused unchanged.

Errors (hwio::Error): connection refused ("No simulator listens on HOST:PORT — start it with
`just sim-run` …"), protocol version mismatch, frame too long (drop + warning).

Bounds: frame ≤ 1024 B, rx queue as J-Link session queue (ADR-0031 limits).

## Decisions requiring user confirmation

| Question | Options | Decision (by user) | ADR |
|---|---|---|---|
| 1. Transport protocol | (a) framed TCP as above; (b) two plain TCP ports (terminal, log); (c) PTY | (a) framed TCP | ADR-0208 |
| 2. CLI option name | `--sim HOST:PORT`; `--transport sim --address …` | `--sim HOST:PORT` | ADR-0209 |
| 3. Threading | own worker thread (like J-Link); owner thread, async QTcpSocket | own worker thread | ADR-0210 |
| 4. Launch the simulator from the app | no (connect only); yes (path + args, process owned by session) | no, connect only | ADR-0211 |
| 5. Reset semantics | warm reboot in process; restart process (only with 4) | warm reboot in process | ADR-0212 |
| 6. Show in release builds | always; developer setting only | developer setting only | ADR-0213 |
| 7. GUI tab (2026-12-22) | picker row vs. button; hide vs. disable J-Link pages; restore; session API | picker row + HOST:PORT field; hide; restore; ConsoleSession + J-Link view | ADR-0214 |

## Implementation steps

- [ ] FDK: console socket in `subsys/fdk/sim` (shell + log backends, `--console-port`), tests in `tools/sim`
- [x] Monitor: `libs/hw/sim` SimLink + frame codec + unit tests
- [x] Monitor: `SimSession`, `Transport::Sim`, registry, device picker entry (GUI on ConsoleSession, ADR-0214)
- [x] Monitor: CLI option, MCP transport kind (CLI on `chester app console|command`, ADR-0209)
- [ ] Docs (en + cs strings), ADRs for the decisions above

## Tests and verification

- Unit: frame codec (split/merged frames, oversize, bad kind), SimSession with a fake QTcpServer.
- Integration (Linux CI): build FDK sim, start it, `hwio command --sim … "fdk version"`, check log line.
- ASan/UBSan/TSan as for other sessions.

## Risks and open points

- native_sim must run in real time (`--rt`) for a usable console.
- The FDK sim side lives in another repo; the protocol version in `H` keeps them in step.
