# ADR-0211 — Monitor only connects to a running simulator

- **Status:** Accepted
- **Date:** 2026-12-22
- **Decided by:** Hynek Moravec (plan 0029, decision 4)

## Decision

Monitor never starts or stops the simulator process; the developer starts it
(`zephyr.exe --rt --console-port=4242`, `just sim-run`). A refused connection is
`sim.connect_failed` with that hint. With auto-reconnect a session retries every 3 s.

## Consequences

- No process management, no paths to `zephyr.exe` in settings.
