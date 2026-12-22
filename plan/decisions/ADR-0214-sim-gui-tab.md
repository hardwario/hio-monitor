# ADR-0214 — The simulator in the GUI: picker row, console-only tab, restored, ConsoleSession

- **Status:** Accepted
- **Date:** 2026-12-22
- **Decided by:** Hynek Moravec (plan 0029, GUI follow-up after the backend; supplements ADR-0213)

## Context

The GUI view models were written for `DeviceSession` (J-Link) only. Showing the "Simulator"
entry (ADR-0213) needs a tab that can hold a `SimSession`.

## Decision

1. **Picker:** with `developer/simulator` on, the probe list has a "Simulator" row; when it is
   selected a HOST:PORT field (default `127.0.0.1:4242`) appears under the list, then Connect.
2. **Pages:** a simulator tab shows only the pages its session can serve (Console); pages that
   need a J-Link (Flash, diagnostics) are hidden in the rail.
3. **Restore:** a simulator tab is saved in `ui/tabs` with its address and restored Disconnected;
   with the setting off it is skipped at restore.
4. **Session API:** `DeviceTabViewModel` owns a `ConsoleSession`; `session()` stays
   `DeviceSession*` (the J-Link view, nullptr for the simulator) for the J-Link pages, and the new
   `consoleSession()` serves the console page. Flash and diagnostics stay unchanged.

## Consequences

- Flash and diagnostics code is untouched; the console view model works on any transport.
- A later BLE tab in the GUI can reuse `consoleSession()`.
