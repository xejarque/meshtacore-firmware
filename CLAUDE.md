# Claude Code instructions

> **TL;DR**
>
> |                |                                                                                                                                                                                                               |
> | -------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
> | Local tests    | Linux: `./bin/run-tests.sh` (`--status` first) · macOS: `./bin/test-native-docker.sh` (Docker); only the suites you changed. Exit 0 GREEN · 1 RED · 2 AMBER · 3 FILTERED · 4 BUSY · 5 ABORTED · 6 UNSUPPORTED |
> | Hardware tests | [meshtastic/meshtastic-mcp](https://github.com/meshtastic/meshtastic-mcp) (`MESHTASTIC_FIRMWARE_ROOT` → this checkout)                                                                                        |
> | Format         | `trunk fmt`                                                                                                                                                                                                   |
> | ESP32 builds   | one `~/.platformio/penv` on `pioarduino==6.2.0` + `platformio==6.2.0`; ESP platform 55.03.312-1 - see [Build toolchain](#build-toolchain-pio-and-python)                                                      |
> | Mirror docs    | `.github/copilot-instructions.md` (canonical) · `AGENTS.md`                                                                                                                                                   |
> | Upstream sync  | `docs/upstream/UPSTREAM_SYNC.md`                                                                                                                                                                              |
>
> **Need this? It's here.**
>
> |                                                           |                                                                                        |
> | --------------------------------------------------------- | -------------------------------------------------------------------------------------- |
> | General helpers (clamp, UTF-8, string fmt…)               | `src/meshUtils.h`                                                                      |
> | Logging macros (LOG_DEBUG / INFO / WARN…)                 | `src/DebugConfiguration.h`                                                             |
> | Elapsed time / deadlines (never bare `millis()` compares) | `src/mesh/Throttle.h`                                                                  |
> | New module skeleton                                       | inherit `ProtobufModule<T>` in `src/mesh/ProtobufModule.h`                             |
> | Observer / event wiring                                   | `src/Observer.h`                                                                       |
> | Test naming (the `src/` rule does **not** apply)          | [copilot-instructions.md#test-naming](.github/copilot-instructions.md#test-naming)     |
> | Test comments (the 1-2 line limit does **not** apply)     | [copilot-instructions.md#test-comments](.github/copilot-instructions.md#test-comments) |

**Read `.github/copilot-instructions.md` first.** That file is the canonical agent-facing document for this repo. It covers project layout, coding conventions, the build system, CI/CD, the native C++ test suite, and the MCP Server & Hardware Test Harness. Read it top-to-bottom before starting any non-trivial change.

This file (`CLAUDE.md`) is a short pointer for Claude Code sessions.

## Build, test, flash and devices

Build, test and flash through the project agents, which work in the checkout they start in: `meshtacore-build` (pio builds), `meshtacore-test` (native tests in Docker) and `meshtacore-flash` (flashing a built firmware). Asking for them by name counts as the user asking for an agent. For everything else on a device, prefer the `mcp__meshtastic__*` tools over ad-hoc scripts: serial and logs (`serial_*`, `logs_window`), device info and config (`device_info`, `get_config`, `set_config`), reboot, `send_text`, packets and events windows. Fall back to the shell when no agent or MCP tool covers the task (for example sending `/mtcl` commands to the node itself).

The MCP `build`, `flash_start` and `erase_and_flash` compile from `MESHTASTIC_FIRMWARE_ROOT`, the main checkout, not from the worktree you are working in, so do not use them from a worktree. Never copy the tree to a temporary folder to build it.

The full native suite takes over 40 minutes: it runs in CI on a pull request to `develop` or `main` that is ready for review (`.github/workflows/meshtacore_pr_tests.yml`), and failures are fixed from that report. Drafts skip it: open pull requests as drafts and mark them ready once the change is final. Locally, run only the suites the change touches; run the full suite only when the user asks for it.

## Branches

- `develop` collects what passes the automated tests: open pull requests against it.
- `main` gets only what was tried on a board and confirmed by the user. It stays the default branch and the web builder compiles from it, so whatever lands there reaches users at once.

## Build toolchain (pio and Python)

ESP32 and nRF52 both build from the **single shared venv at `~/.platformio/penv`**, pinned to **exactly `6.2.0`** for both `pioarduino` and `platformio`. This is what every workflow and `bin/build-esp32.sh` install, so a local build matches CI.

```bash
rm -rf ~/.platformio/penv
python3.12 -m venv ~/.platformio/penv
~/.platformio/penv/bin/pip install "pioarduino==6.2.0" "platformio==6.2.0"
```

Check it (both lines must say `6.2.0`):

```bash
~/.platformio/penv/bin/pio --version && ~/.platformio/penv/bin/pip list | grep -Ei '^(platformio|pioarduino) '
```

**Never `6.2.0.post1`.** It is a prerelease that sorts below `6.2.0` for semver, so the ESP platform's `engines.platformio >=6.2.0` check fails with `IncompatiblePlatform`. Pin the exact release (CI also exports `UV_CONSTRAINT`/`PIP_CONSTRAINT` for this).

### The core and the ESP platform are a matched pair

`variants/esp32/esp32-common.ini` uses platform **`55.03.312-1`** (pioarduino, `engines >=6.2.0`). Going back to the meshtastic fork `55.03.311` (`engines >=6.1.19`) works with either core. Either both move or neither does.

If an ESP32 link fails with `No module named 'SCons.Tool.FortranCommon'`, re-check the pins above; do not hand-install `tool-scons` or patch `FortranCommon.py`.

### Verify with a clean build, never an incremental one

An incremental `pio run` can report SUCCESS while never touching the scons install path, so it proves nothing about the toolchain. Always drop the env directory first:

```bash
rm -rf .pio/build/heltec-v3
pio run -e heltec-v3          # expect SUCCESS
```

With 6.2.0 + 312-1 a clean `heltec-v3` build ends in SUCCESS (about 8 min on a cold cache). A run that dies in ~30 s at link with the FortranCommon error means the venv is mixed or on `6.2.0.post1`.

**Never let two cores share one checkout.** `.pio/build/` is a single directory for all envs, and `clean_build_dir()` deletes the whole thing whenever `compute_project_checksum()` changes - and that checksum includes the core version string. Two cores therefore wipe each other's artifacts on every alternation, leaving `release/` empty with no build error to point at.

## Worktrees

Before creating or removing a worktree, follow the "Worktrees" section of `AGENTS.md`.
