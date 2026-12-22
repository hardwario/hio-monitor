# ADR-0213 — The simulator is offered only with a developer setting

- **Status:** Accepted
- **Date:** 2026-12-22
- **Decided by:** Hynek Moravec (plan 0029, decision 6)

## Decision

The GUI shows the "Simulator" device entry only when the setting `developer/simulator` is on
(default off). The CLI option and the MCP device id are always available (developer tools anyway).

## Consequences

- Release users do not see a device they cannot use.
