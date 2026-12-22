# ADR-0212 — Simulator reset is a warm reboot in the process

- **Status:** Accepted
- **Date:** 2026-12-22
- **Decided by:** Hynek Moravec (plan 0029, decision 5)

## Decision

`Capability::Reset` of a SimSession sends an `R` frame: the simulator calls `sys_reboot` (the flash
file stays). The reboot closes the connection; the session reports Disconnected and reconnects
(always after a reset it asked for, also without auto-reconnect).

## Consequences

- Reset works without Operations; the console reconnects by itself after it.
