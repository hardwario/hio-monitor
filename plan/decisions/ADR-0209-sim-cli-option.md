# ADR-0209 — CLI option `--sim HOST:PORT`

- **Status:** Accepted
- **Date:** 2026-12-22
- **Decided by:** Hynek Moravec (plan 0029, decision 2)

## Context

The CLI needs a way to reach a simulated CHESTER instead of a J-Link probe.

## Options considered

1. **`--sim HOST:PORT` (chosen).**
2. `--transport sim --address HOST:PORT`.

## Decision

`hwio chester app console` and `hwio chester app command` take `--sim HOST:PORT` (a bare `PORT`
means `127.0.0.1:PORT`). With it the J-Link options are not used. The plan's `hwio console` /
`hwio command` are these commands (the CLI has no top-level `console` / `command`). MCP reaches a
simulator by the device id `sim:HOST:PORT` (kind `sim`).

## Consequences

- Short to type; reads like `--ble`-less py-hardwario commands.
