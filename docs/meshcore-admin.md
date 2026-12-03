# MeshCore remote administration

## Goal

Administer MeshCore **repeaters and room servers** from this node, with Nexus commands, without a second device. A MeshCore repeater has its own admin password and a command line (`tx 22`, `status`, `reboot`...). Until this feature the node could hear repeaters but not manage them.

```text
/mtc MCORE PASS <target> <password>   save the password of a repeater or room (RAM; /mtc SAVE persists it)
/mtc MCORE CMD  <target> <command>    log in with it and run one CLI command; the answer comes back as a second message
/mtc MCORE ADMIN [HEARD|DEL <target>] the nodes with a saved password, the ones heard lately, or forget one
```

The full command reference is in [meshcore.md](meshcore.md#repeater-and-room-administration). This file is the design, the state and what is left.

## Where this work lives

| Item         | Value                                                                       |
| ------------ | --------------------------------------------------------------------------- |
| Worktree     | `/Users/xavier.ejarque/git/meshtacore-firmware-meshcore-admin`              |
| Branch       | `feat/meshcore-admin`, rebased on `main`                                    |
| Feature flag | `MESHTASTIC_ENABLE_MESHCORE_ADMIN` (needs `MESHTASTIC_ENABLE_MESHCORE_COMPANION`) |
| Default      | on for ESP32 and for nRF52 without a screen; off for nRF52 with a screen (flash) |
| Tests        | `./bin/test-native-docker.sh -f test_meshcore_admin`                        |

## Design

| File                                     | Responsibility                                                                                  |
| ---------------------------------------- | ----------------------------------------------------------------------------------------------- |
| `src/mesh/MeshCoreAdmin.h/.cpp`          | Credentials, heard ring, target resolution, login/command state machine, sessions, timeouts.     |
| `src/mesh/MeshCoreAdminFile.h`           | `MCA` v1 credential image with CRC32.                                                           |
| `src/mesh/MeshCoreCompanionCodec.cpp`    | `encodeAnonLogin`, `decodePathResponse`, `decodeDirectTextType` (CLI text).                      |
| `src/mesh/MeshCoreCompanion*.cpp`        | Hooks: verified ADVERTs feed the heard ring, PATH and TXT_MSG replies reach the admin, `service()` drives timeouts, `setIdentity()` aborts. |
| `src/mesh/RadioLibInterfaceMeshCore.cpp` | Load and save `/prefs/meshcore_admin.bin`.                                                      |
| `src/modules/NexusMeshCoreCommand.cpp`   | `PASS`/`CMD`/`ADMIN` dispatch; the final answer is delivered from `NexusModule::runOnce()`.      |

### Why two small tables, and neither is the contact table

`main` keeps repeaters in a table of 3-byte key prefixes, apart from the contacts, and a login needs the whole 32-byte key. So the admin owns what it needs:

- **Credentials** (up to 8, about 82 B each): key, type, name and password. The only thing saved to flash, and only when something changed (a revision counter): a device that never sets a password has no file and never writes one.
- **Heard ring** (up to 12, about 70 B each, RAM only): the whole key of the repeaters and rooms whose ADVERT was verified. This is where a node comes from the first time it gets a password; the least recently heard gives way. A node with a saved password no longer needs it.

Rooms take no slot in the contact table or the node DB, so they cannot evict a chat contact. (When talking in rooms is added, that is a separate design.)

### Protocol, checked against MeshCore (`examples/simple_repeater/MyMesh.cpp`)

- Login is `ANON_REQ`: target hash, our key, a 2-byte HMAC, AES(`[timestamp][password]`; a room also takes `[sync_since]`). The repeater rejects a timestamp not newer than the last one it took from us as a replay, and does not answer a wrong password at all.
- The answer is a `PATH` frame whose extra type is `RESPONSE`: `[0..3]` timestamp, `[4]` code (0 = OK), `[6]` is-admin, `[7]` permissions, 13 bytes.
- A command is a direct `TXT_MSG` with `TXT_TYPE_CLI_DATA`. The repeater accepts a timestamp **at least** the last one. An **equal** timestamp is a retry: it is not run again and **no reply is sent**.
- So a resend repeats the command's timestamp and does **not** log in again (a new login would raise the repeater's last timestamp above it and the command would be dropped). The command timestamp is taken after the login, never before.

### Threading

`MeshCoreAdmin` has its own lock. The companion lock is taken first and calls into the admin (`noteHeard`, `onPathResponse`, `onCliText`, `service`, `abort`); the admin never calls back into the companion holding its lock, except `nextTxTimestamp()` (its own leaf lock) and the identity getters. Keep that order.

## State

| Step                                                                   | Status                                                                 |
| ---------------------------------------------------------------------- | ---------------------------------------------------------------------- |
| Rebase on current `main` (companion split, repeater table)             | Done (`885a55d02`)                                                     |
| `ADMIN` replaces `ROOMS`; heard ring; revision-based save              | Done                                                                   |
| Resend with the same timestamp, no new login                           | Done                                                                   |
| Native tests (`test_meshcore_admin`)                                   | Done: 30 of 30                                                         |
| Full native suite                                                      | Done: 105 suites, 2143 cases, 0 failures                               |
| Builds (flash)                                                         | Done: `thinknode_m1_meshcore` 92.2 %, `rak4631` 80.5 %, `muzi-base` 93.6 %, `heltec-v3` 67.3 % |
| Authorization gate (signed or local only)                              | **Not done, blocks the merge**                                         |
| Validation against a real repeater and room                            | Not done                                                               |

## What is left

1. **Authorization (blocks the merge).** Decided: `PASS`/`CMD` only when the command is signed (XEdDSA, trusted key) or comes from the local phone API (`/mcl`, `/mtcl`); never from RF without a signature. Not implemented yet: without it, anyone who can send `/mtc` over the radio can use these two commands. Find where Nexus gates a command and refuse them there, with tests.
2. The `scopeCmd`/`scopeLocal` buffers in `NexusModule.cpp` are 160 bytes, so a long `CMD` is refused by the command scope. Raise them (about 240) and test a 160-byte command.
3. `saveMeshCoreSettings()` ignores whether the credential save worked; report it.
4. Clean Code leftovers: `MAX_PASSWORD_LEN` (companion) and `PASSWORD_LEN` (file) are two sources of truth; `handleCommand` still parses and dispatches in one place.
5. Match the login answer to our request by more than the 1-byte hash (the request's timestamp is not echoed, so this needs a different check).
6. More tests: identity changed during a login, a 160-byte command, a failed save.
7. Try it on a real repeater and room: wrong password, non-admin, a command with no output, the resend, a room.
8. Run `trunk fmt` on the touched files only.
9. Split the WIP commit into small ones (codecs, admin, Nexus, persistence, docs) before merging to `main`.

## Operational notes

- **Plaintext passwords**: anyone who can read the flash can recover them; encrypting under a key on the same flash would not help.
- **No clock, no command**: `CMD` needs a valid wall-clock time (the repeater compares timestamps). `PASS` does not.
- **No output looks like a lost reply**: a command that prints nothing, and a reply lost on the air, both end as `no command reply ... may have run`.
- **One operation at a time**, not per target.
- **Admin scope is narrow**: it runs CLI commands only; no channel, region or advert settings through this path.
- **Formatting**: run `trunk fmt` on the files being changed, not over the whole checkout.
