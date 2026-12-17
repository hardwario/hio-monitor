# 0029 — Nightly test suite

- **Status:** Draft
- **Milestone:** M8 (quality gate before beta), continues after release
- **Author:** Claude (plan session), 2026-12-17
- **Related ADRs:** ADR-0010 (tests), ADR-0140 (HIL CI), ADR-0152 (fuzz smoke), ADR-0034 (rttt robustness)
- **Depends on:** 0023 (CI repair), 0024 (`HWIO_` prefix). Sibling: weekly suite plan (session `weekly-tests`,
  HIL on a real CHESTER + J-Link) — **this plan contains no hardware**.

## Context

`ci.yml` runs on `pull_request`, `push` to `v2-dev` and as the release gate (`workflow_call`). Per push it already runs:
Linux `debug/release/asan/tsan/coverage/tidy`, `linux-fuzz` (60 s per MCP target, 10 min catalog parser),
macOS `debug/asan/release`, Windows `debug/release`, packaging. There is no `schedule` trigger and no test that
runs longer than a push budget allows. Bugs that need time or repetition to appear (races, slow leaks, buffer
bounds under sustained load, reconnect loops, rare fuzz inputs) are therefore only found by users.

Also open: Freelo 34543362 — after `detach()` the nRF52840 stays in debug mode (DP CTRL/STAT
CDBGPWRUPREQ/CSYSPWRUPREQ left set, higher current) because `JLinkProbe::close()` only calls `JLINKARM_Close`.
The fix belongs to its own plan; this plan adds the **regression test in the fake J-Link** that the nightly runs
(and that can also go into the push CI once the fix lands).

## Goals / Non-goals

Goals
- One nightly workflow that finds what push CI cannot: long runs, repetition, stress, long fuzzing.
- Every test runs without hardware (fake J-Link, fake BLE scenarios, fake nRF Util), headless, deterministic seeds
  logged so a failure can be reproduced locally.
- Clear failure reporting with artifacts (logs, sanitizer reports, crashing inputs, coverage diff).
- Regression test for Freelo 34543362 (DP power-down on detach) on every detach path.

Non-goals
- HIL on CHESTER + J-Link, PPK2 current measurement, GUI HIL → weekly suite.
- Changing the push CI (except the optional promotion of the 34543362 test, see decisions).
- Release / packaging changes.

## User experience

None for end users. For developers: a nightly status badge, a GitHub issue (or other channel, see decisions) per
failing night, artifacts downloadable from the run.

## CLI

None (tests use existing CLI commands: `hwio chester app console`, `hwio ble console`, `hwio jlink list`, MCP stdio).

## Design

### Trigger and target

- `.github/workflows/nightly.yml`, triggers `schedule` (proposal `cron: "30 1 * * *"` UTC) and `workflow_dispatch`
  (inputs: `suite` filter, `fuzz_minutes`, `soak_minutes`).
- Checks out `v2-dev` (after the 0018 switch: `main`). Skips itself when the tip commit was already tested green
  the previous night (cache key = commit SHA) — saves runner minutes on quiet days.
- Reuses the `ci.yml` toolchain setup (LLVM 21, Qt 6.8.3 via aqtinstall, CPM cache); extraction of the setup into a
  composite action is a sub-question (D7).

### Jobs (each is a matrix entry; budget = wall clock on a hosted runner)

| # | Job | What it adds over push CI | Budget |
|---|---|---|---|
| N1 | `sanitizer-repeat` (linux-asan, linux-tsan) | `ctest --repeat until-fail:N` (proposal N=20) for tests labelled `concurrency` (session worker, BleHost, MCP HTTP, console log) + whole suite ×3 with `--schedule-random`; TSan with `halt_on_error=1`, `history_size=7` | 2 × 45 min |
| N2 | `ubsan-strict` | if UBSan is part of `linux-asan`: run with `-fno-sanitize-recover=all` and `UBSAN_OPTIONS=print_stacktrace=1` (check what the preset already does) | in N1 |
| N3 | `e2e-sim` | long CLI/MCP end-to-end against the fake J-Link and **all** `tests/ble_scenarios/*.json` (loop over the directory, not a fixed list), under ASan build | 30 min |
| N4 | `soak` | stress / long-run tests (new label `soak`, excluded from push via `ctest -LE soak`), see below; under ASan + one run under TSan | 60 min |
| N5 | `fuzz-long` | all libFuzzer targets 15 min each (`http_parser_fuzz`, `json_rpc_fuzz`, `catalog_page_fuzz` + new targets below); corpus persisted between nights | ≤ 90 min |
| N6 | `coverage-trend` | linux-coverage incl. soak/e2e; publish lcov + compare with previous night (fail only on drop > X %, D5) | 40 min |
| N7 | `tidy-full` | `linux-tidy` with the full check set incl. slow checks disabled in push (if any), plus `clang-format` and `check_translations` | 40 min |
| N8 | `macos-tsan`, `windows-asan` | sanitizer builds not in push CI (macOS has only asan; Windows has none) — needs new presets `macos-tsan`, `windows-asan` (clang-cl `/fsanitize=address`) | 2 × 60 min |
| N9 | `e2e-sim` on macOS + Windows | N3 on the release builds of both OSes (fake J-Link `.dylib`/`.dll`, fake BLE) | 2 × 30 min |
| N10 | `regression-34543362` | see below; ~1 min, also part of N3 | — |

Total ≈ 8–9 runner hours/night on hosted runners, jobs parallel → wall clock ≈ 90 min.

### Soak / stress tests (N4, new, all against fakes)

Fake J-Link scenario keys already present (`stream.linesPerSecond`, `vtref` steps, `registeredAfterMs`) make most of
this a scenario + test, not a fake change.

- **S1 Long RTT stream:** `stream` 5000 lines/s on Terminal + Logger for 10 min; assert: no loss reported beyond the
  documented overflow counter, `ConsoleLog` / ring buffer RSS stays below its documented bound (sample RSS every
  10 s, slope ≈ 0), GUI model (Qt Quick Test, offscreen) stays bounded.
- **S2 Reconnect loop:** `vtref` toggling 3300 ↔ 0 mV every 2–5 s (seeded random) for 15 min; assert each drop →
  Disconnected, each power-up → reconnect within 3 s + 1 period (ADR-0034), no thread/fd/handle growth, no
  duplicated sessions. Same for stale control block (zero-size terminal after "reflash").
- **S3 Attach/detach churn:** 1000 × attach → command → detach, and 200 × tab open/close via ViewModel; checks
  library copy unload (ADR-0030), fd count, thread count, and **DP power-down after every detach** (N10).
- **S4 Write pressure:** console send with a slow `down` buffer (size 16) — chunked writes must hit the 2 s timeout and
  report it, never spin.
- **S5 BLE churn:** `drop.json`, `adapter_off_after_drop.json`, `permission_then_off.json` looped 500×;
  `many.json` scan for 10 min (scanner list bounded).
- **S6 MCP load:** HTTP transport with N parallel clients × `send_command` for 10 min; bounded queues, no leaked
  connections.
- **S7 Bounded history/logs:** write past every documented limit (command history, device log rotation, diagnostic
  log); assert files stay within the limit.

Each soak test prints its seed; `HWIO_SOAK_SECONDS` scales duration (default short for local runs).

### New fuzz targets (N5)

Candidates (only parsers that read external data): Intel HEX parser (`libs/firmware`), firmware zip / manifest,
LTE inputs, CLI argument → command mapping, RTT line splitter / UTF-8 decoder in the console, BLE NUS frame
reassembly, settings INI migration, fake-scenario parser is **not** a target (test-only). Seed corpora committed
(text, small; binary seeds via LFS per CLAUDE.md).

### Regression test for Freelo 34543362 (N10)

Fake J-Link change (test-only code, `tests/fake_jlink/fake_jlink.cpp`):
- Model DP CTRL/STAT per probe: `JLINKARM_CORESIGHT_WriteAPDPReg(reg=1 /*CTRL/STAT*/, APnDP=0, v)` stores
  CDBGPWRUPREQ (bit 28) / CSYSPWRUPREQ (bit 30) and mirrors them into ACK bits 29/31 (optionally delayed by a scenario
  key `"powerUpAckDelayMs"`); `ReadAPDPReg` returns them; `Connect` sets both REQ+ACK (as real attach does).
- On `JLINKARM_Close` record the final DP state into an inspection channel: an append-only JSON-lines file named by
  `HWIO_FAKE_JLINK_TRACE` (works across the per-session library copies, ADR-0030), e.g.
  `{"event":"close","sn":123,"ctrlStat":"0x00000000","resetSinceConnect":false}`.
- Optional scenario flag `"ignorePowerDown": true` simulates a target whose ACK never clears (to test the timeout
  path of the fix).

Tests (GTest + CLI e2e), one per path from the issue, each asserting `ctrlStat & 0xF0000000 == 0` at close
(or, if the user picks the reset variant, a reset-without-halt recorded):
1. CLI `hwio chester app console` → SIGINT/EOF.
2. `DeviceSession` Disconnect.
3. GUI tab close (`AppViewModel::removeTab` → `SessionWorker::shutdown`) — Qt Quick Test offscreen.
4. Application quit with an attached session.
5. Auto-reconnect cycle (VTref drop/return) → final detach.
6. `releaseProbe()` before nRF Util (fake nRF Util).
7. MCP `probe_tools` paths.
8. Timeout path: `ignorePowerDown` → detach still completes within its bound, error/diagnostic logged, no hang.

Until the fix lands, the test is marked expected-fail (`WILL_FAIL` / disabled with a link to the issue) so the
night stays green and flips the moment the fix lands — or it stays red as a reminder (D9). Real current check with
PPK2 belongs to the weekly HIL suite.

### Reporting

- Job summary (`$GITHUB_STEP_SUMMARY`): table of jobs, failing tests, seeds, sanitizer first frame, fuzz crash
  file names; reuse `.github/ci-failure-notes.py`.
- Artifacts (14 days): ctest logs, sanitizer logs, RSS/fd samples (CSV), fuzz crashers + minimised inputs, lcov.
- Notification on failure / recovery only (not every green night), channel per D6. Deduplication: one open issue
  per failing job, comment on repeated failures, auto-close on the next green night.
- Flaky handling: a test that fails and passes on rerun is reported as **flaky** (separate list), not hidden.

### Bounds

Every job has `timeout-minutes`; every soak test has its own ctest `TIMEOUT`; fuzz uses `-max_total_time` and
`-rss_limit_mb=2048`; corpus cache size capped (e.g. 50 MB per target, `-merge=1` nightly).

## Decisions requiring user confirmation

| # | Question | Options | Decision (by user) | ADR |
|---|---|---|---|---|
| D1 | Runner | (a) GitHub-hosted only (Linux/macOS/Windows; free for public repo) · (b) self-hosted Linux for heavy jobs (N1/N4/N5) + hosted macOS/Windows · (c) all self-hosted | | |
| D2 | Schedule and branch | (a) daily 01:30 UTC on `v2-dev` (→ `main` after 0018) · (b) Mon–Fri only · (c) skip when no new commit (proposed, combinable) | | |
| D3 | Time budget per night | (a) ~90 min wall / ~9 runner-h (table above) · (b) reduced ~45 min (no N8/N9, fuzz 5 min/target) · (c) other | | |
| D4 | Fuzz corpus persistence | (a) `actions/cache` per target · (b) commit interesting inputs back via PR (manual) · (c) separate repo/branch | | |
| D5 | Coverage gate | (a) report only · (b) fail on drop > 1 % vs. previous night · (c) fixed minimum per lib | | |
| D6 | Where to report failures | (a) GitHub issue (auto open/comment/close) · (b) e-mail / GitHub notifications only · (c) Slack/Teams webhook (new secret) · (d) Freelo task in project app-monitor (641335) via API (new secret) | | |
| D7 | Workflow structure | (a) new `nightly.yml` reusing a new composite action for toolchain setup (refactor of `ci.yml`) · (b) `nightly.yml` with copied setup · (c) add `schedule` to `ci.yml` + extra jobs gated by `github.event_name` | | |
| D8 | New presets / sanitizers | `macos-tsan`, `windows-asan` (clang-cl), UBSan non-recoverable — add all / some / none | | |
| D9 | 34543362 test before the fix | (a) expected-fail, flips when fixed · (b) red until fixed · (c) add only together with the fix (in its plan) | | |
| D10 | 34543362 expected behaviour | (a) DP CTRL/STAT = 0 + wait for ACK clear (timeout?) · (b) reset without halt · (c) both, configurable — needs the fix plan; test follows | | |
| D11 | Fake J-Link inspection channel | (a) `HWIO_FAKE_JLINK_TRACE` JSON-lines file · (b) extra exported test function in the fake lib · (c) other | | |
| D12 | Promote to push CI | Should N10 and a short S1/S3 (≤ 1 min) also run on push? | | |
| D13 | Soak in GUI | Include Qt Quick offscreen soak (S1 model, S3 tab churn) or backend/CLI only | | |
| D14 | Overlap with weekly | Confirm split: nightly = fakes only; weekly = HIL + PPK2 + longer soak/fuzz (e.g. 1 h/target)? | | |

## Implementation steps

- [ ] A. Fake J-Link: DP CTRL/STAT model, `HWIO_FAKE_JLINK_TRACE`, `ignorePowerDown` (D10, D11)
- [ ] B. Regression test 34543362 for all 8 paths (D9)
- [ ] C. ctest labels `concurrency`, `soak`, `e2e-sim`; push CI excludes `soak`
- [ ] D. Soak tests S1–S7 with `HWIO_SOAK_SECONDS` and RSS/fd/thread sampling helper
- [ ] E. New fuzz targets + seed corpora
- [ ] F. Presets per D8
- [ ] G. `nightly.yml` (+ composite action per D7), corpus cache, skip-if-tested
- [ ] H. Reporting per D6, flaky list, job summary
- [ ] I. Docs: CLAUDE.md commands, `0005-build-ci-release.md`, roadmap

## Tests and verification

- `workflow_dispatch` run with short durations is green except the expected-fail N10.
- Each soak/fuzz job proven to detect a planted bug once (temporary branch: unbounded buffer, data race, missing
  power-down) — then reverted.
- Nightly runs 5 consecutive nights; budget within D3; no flaky test unreported.
- clang-tidy/format clean for all new test code.

## Risks and open points

- Hosted-runner timing noise → soak assertions must use slopes/bounds, not absolute timings.
- TSan on macOS and ASan on Windows/clang-cl with Qt binaries may produce false positives (suppressions needed,
  cf. plans 0019/0020).
- The fake can only check what we model; real DP behaviour and current draw are verified in the weekly HIL (PPK2).
- Plan number 0029 may collide with the weekly plan — coordinate numbering before commit to `v2-dev`.
