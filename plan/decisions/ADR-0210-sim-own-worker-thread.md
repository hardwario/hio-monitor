# ADR-0210 — SimSession owns its worker thread

- **Status:** Accepted
- **Date:** 2026-12-22
- **Decided by:** Hynek Moravec (plan 0029, decision 3)

## Context

QTcpSocket could run on the owner thread asynchronously; the J-Link session uses its own worker
thread (ADR-0031).

## Options considered

1. **Own worker thread, like J-Link (chosen).**
2. The owner thread with an asynchronous QTcpSocket.

## Decision

Each `SimSession` owns a `QThread` with an event loop. The thread owns the `SimLink` (QTcpSocket,
frame codec) and the console pipeline (line assemblers, prompt, console file). The facade posts
commands with queued calls; the worker reports through a bounded event channel (capacity 10000,
only device output lines are dropped when full), as BleSession. `close()` stops and joins the thread.

## Consequences

- A slow GUI never stalls the socket, and the console file is written off the owner thread.
- One thread per simulator session (at most `SessionRegistry::maxSessions`).
