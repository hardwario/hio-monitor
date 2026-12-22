# ADR-0208 — Simulator console: one framed TCP connection

- **Status:** Accepted
- **Date:** 2026-12-22
- **Decided by:** Hynek Moravec (plan/features/0029-sim-transport.md, decision 1)

## Context

The CHESTER FDK runs on `native_sim`. HARDWARIO Monitor needs its shell and its log apart, as RTT
buffers 0 and 1 on a real device.

## Options considered

1. **One TCP connection with frames `kind (1 B) | length (2 B LE) | data` (chosen).**
2. Two plain TCP ports (terminal, log).
3. A PTY.

## Decision

The simulator listens on `--console-port N` (127.0.0.1). Frames: `H` hello (`<protocol> <banner>`,
first, simulator to client), `T` terminal (both ways), `L` log (to the client), `R` reset request (to
the simulator). Frame data at most 1024 bytes (FDK `FRAME_MAX`). Protocol version `1`; a different
version ends the session with `sim.protocol_mismatch`. A frame of an unknown kind is ignored; a
length over 1024 ends the connection (the stream cannot be resynchronised).

## Consequences

- One connection to manage; the split mode's frame format is reused on the FDK side.
- Monitor's `libs/hw/sim` holds the codec; FDK `tools/sim/console_client.py` is the reference client.
