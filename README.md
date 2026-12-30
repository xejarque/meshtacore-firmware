<div align="center" markdown="1">

<img src="custom_builder_web/logo.svg" alt="" width="88" />

# Meshtacore

**Two meshes, the same radio.**

Meshtastic® firmware that also hears, writes and relays [MeshCore](https://github.com/meshcore-dev/MeshCore), and takes orders over the air.

[**Website**](https://xejarque.github.io/meshtacore-firmware/) · [Install](https://xejarque.github.io/meshtacore-firmware/update.html) · [Build your own](https://xejarque.github.io/meshtacore-firmware/builder.html) · [Manual (Spanish)](https://xejarque.github.io/meshtacore-firmware/docs/) · [Releases](https://github.com/xejarque/meshtacore-firmware/releases)

</div>

Based on Meshtastic firmware 2.8.3 and Jentastic/Nexus. Releases are tested on only a few boards: read the notes of each one, and try it at home before you put it on a repeater people depend on.

## Why Meshtacore

Meshtastic and MeshCore are two LoRa mesh ecosystems that normally live on separate radios. When both networks share the same frequency, bandwidth and spreading factor, the only thing separating them is the sync word. Meshtacore turns one SX126x into a node that listens to both:

- it repeats MeshCore traffic, extending a MeshCore mesh with hardware you already have deployed;
- it exposes MeshCore group channels and direct messages inside the Meshtastic client, so one phone can talk to both worlds;
- it keeps Meshtastic working as before, on the same radio and the same antenna.

No second radio, no second antenna, no second power budget.

Good fits: clubs and events that run both ecosystems, Meshtastic solar or repeater sites that can also cover a MeshCore mesh, and anyone testing MeshCore interoperability without dedicating a node to it.

## What it adds to stock Meshtastic

|                                         | Meshtastic 2.8.3           | Meshtacore                                                       |
| --------------------------------------- | -------------------------- | ---------------------------------------------------------------- |
| Meshtastic network, apps and encryption | Yes                        | Yes, unchanged                                                   |
| Hear and relay MeshCore                 | No                         | Yes, on by default                                               |
| MeshCore channels and direct messages   | No                         | Yes, inside the Meshtastic app                                   |
| MeshCore identity and regions           | No                         | Yes                                                              |
| Remote administration                   | From the app, node by node | Also as text commands, to one node, a board type, a group or all |
| Admin keys                              | 3                          | 3, plus 4 you can add and revoke over the air                    |
| Scheduled tasks and macros              | No                         | 8 tasks, 4 macros                                                |
| Rules by battery voltage                | No                         | 4 rules                                                          |
| Battery chemistry                       | At build time              | With a command                                                   |
| After a factory reset                   | Region unset               | Gets admin keys, channels, radio settings, role and name back    |
| Firewall and rate limits for MeshCore   | No                         | Yes, optional                                                    |
| Factory settings                        | LongFast, no region        | SFNarrow, EU_868                                                 |

Traffic management, hop scaling, geofences and games come from Meshtastic itself and are here too.

## Features

### Remote control: the Nexus commands

Send a message on a trusted channel and the node obeys. There are more than a hundred commands.

```text
/mtc HEALTH          battery, memory and uptime
/mt-group 2 STATS    only the nodes in group 2
/mc VECINOS          which MeshCore repeaters it hears
/mtcl CHEM LIFEPO4   local: nothing goes on air
```

- `/mt` is for Meshtastic, `/mc` for MeshCore and `/mtc` for both. A trailing `l` runs the command on your own node only. `-device`, `-node`, `-mac` and `-group` pick who listens.
- **Security**: by default anyone with the key of the Nexus channel can send commands. Turn on `REQ_SIG` to require a signature. See [remote administration](https://xejarque.github.io/meshtacore-firmware/docs/administracion-remota.html).
- **Recovery**: a rescue copy survives a factory reset, and the vault saves, compares and restores a configuration.
- **Power**: LiPo, NiMH, sodium and LiFePO4 batteries, voltage rules, storm sleep up to 24 hours, and a watchdog for low memory or 12 hours without reception.
- **Diagnostics**: noise, `FREQSCAN`, `NETSCAN`, watchlists and statistics per network.

Full list: [docs/mtc-commands.md](docs/mtc-commands.md).

### One radio, two networks

- **Hybrid sync word RX**: register `0x14B4` receives Meshtastic (`0x2B`) and MeshCore (`0x12`) on one SX126x. TX still uses each protocol's own sync word, so both meshes hear a native frame.
- **Meshtastic first**: a frame that parses as MeshCore is first trial-decrypted with our channels. Only if that fails is it handled as MeshCore, so Meshtastic traffic is never sacrificed for the bridge.
- **LR11x0 and LR2021**: they alternate between both sync words during the preamble, for SF5 to SF8 with a 16 symbol preamble. Other profiles fall back to `0x1B`, which keeps Meshtastic whole but only hears MeshCore frames that arrive weak. `/mtc MESHCORE HYBRID MC` puts MeshCore first instead. It was last tested on a T1000-E next to the sender in 2.8.401 ([docs/board-test.md](docs/board-test.md)); LR2021 has no recorded test on a board.
- **Not on SX127x or SX128x**: those boards run Meshtastic only.

### MeshCore repeater

- Flood relay with path-independent dedupe (last 160 packet hashes, no expiry), so a copy arriving late over a slow spreading factor is still recognised as a duplicate.
- Channel access as [ZephCore](https://github.com/liquidraver/ZephCore) 1.19.0 does it: every forward and every retry waits one listen-before-talk slot draw counted from the end of the last reception, a window that grows with the duplicates neighbours hear, a global hold while the channel is busy, and `cad.ceiling` so a frame is not held back for ever. A priority queue of 8 puts routed traffic and flooded ACKs first.
- An adaptive CAD that learns the detection threshold of its listen-before-talk scan from the noise floor and probes, and a twin guard that refuses damaged copies of a flood already forwarded.
- Its own thread, so relay timers never compete for the radio thread's single notification slot.
- Direct frames forwarded when we are the next hop (our hop removed), direct TRACE with our SNR appended, MULTIPART ACK downgraded to a plain direct ACK.
- ADVERT floods capped at 8 hops. Region-scoped floods follow the regions you configure with `/mc REGION`.

### Bridge to the Meshtastic client

- **Group text**: channels named `MC:<name>` carry a MeshCore group PSK. A fresh install seeds `MC:Public`, `MC:#test` and `MC:#bot`. Text sent on one of those channels goes out as a MeshCore `GRP_TXT`; received group text appears in the app with the real sender name, the path's hop count and, on direct reception, live SNR/RSSI.
- **Direct messages**: one-to-one chat with MeshCore contacts from the Meshtastic client. ECDH derived from the repeater identity, `TXT_MSG` and ACK handling, contacts learned from signed ADVERTs (the 16 most recent are kept in flash), routes learnt from the contact's path returns and kept once they deliver, up to three attempts (direct while a route is known, the last by flood), delivery confirmed by the MeshCore ACK or reported as failed after the last attempt.
- **`/stats`**: a direct message to the node answers with per-protocol contention measurements (CAD hits, airtime) for Meshtastic and MeshCore.

### Real repeater identity

- Ed25519 identity persisted with `SafeFile` in `/prefs/meshcore_identity.bin`, so the MeshCore public key survives reboots.
- Signed ADVERTs named after the Meshtastic owner: a flood 3 minutes after boot and then every 12 hours. `/mc ADVERT` changes the period from 1 to 168 hours.
- Answers `NODE_DISCOVER_REQ` and appends its own hash to the path. The node shows up in the MeshCore companion's neighbour search.
- Advertises as a chat node unless the Meshtastic role is `ROUTER`, `ROUTER_LATE` or `REPEATER`.

### Built to coexist

- ADVERT signatures are verified before forwarding and again just before TX.
- Relay traffic is never decrypted; group and direct messages are only decoded when we hold the key.
- Receive prioritises Meshtastic, transmit always uses the protocol that owns the frame.

## Quick start

### Requirements

- A board from [nexus-targets.txt](nexus-targets.txt): 77 builds, 23 for nRF52 and 54 for ESP32. MeshCore needs an SX126x, LR11x0 or LR2021 radio.
- [PlatformIO](https://platformio.org/).
- Both networks configured with the same frequency, bandwidth and spreading factor. Meshtastic and MeshCore use different sync words, which is exactly what the hybrid receive exploits.

### Build and flash

```bash
git clone https://github.com/xejarque/meshtacore-firmware.git
cd meshtacore-firmware
pio run -e thinknode_m1_meshcore
pio run -e thinknode_m1_meshcore -t upload --upload-port <port>
```

| Env                                | Purpose                                                                      |
| ---------------------------------- | ---------------------------------------------------------------------------- |
| `thinknode_m1_meshcore`            | Release build: sniffer, relay, companion and hybrid sync word.               |
| `thinknode_m1_meshcore_rxtest`     | Receives on MeshCore's own sync word (`0x1424`) to isolate the hybrid value. |
| `nrf52_promicro_diy_tcxo_meshcore` | DIY nRF52840 Pro Micro with a TCXO SX126x, MeshCore enabled.                 |

### Build flags

MeshCore support is on by default; pass `-D<flag>=0` to opt out.

| Flag                                     | Default  | Effect                                                                                        |
| ---------------------------------------- | -------- | --------------------------------------------------------------------------------------------- |
| `MESHTASTIC_ENABLE_MESHCORE_SNIFFER`     | `1`      | Parse MeshCore frames from the radio without entering the Meshtastic routing pipeline.        |
| `MESHTASTIC_ENABLE_MESHCORE_RELAY`       | `1`      | Re-broadcast MeshCore floods (implies the sniffer).                                           |
| `MESHTASTIC_ENABLE_MESHCORE_COMPANION`   | `1`      | Expose `MC:` group channels and MeshCore direct messages to the client (implies the sniffer). |
| `MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC` | `1`      | SX126x hybrid RX sync word (implies the sniffer).                                             |
| `MESHTASTIC_MESHCORE_RX_SYNCWORD`        | `0x14B4` | Raw SX126x sync word register value used in RX.                                               |

### Tuning the hybrid sync word

`0x14B4` (MeshCore's first sync nibble, Meshtastic's second) was measured SX1262 to SX1262 on a ThinkNode M1 and receives both networks. The mirror candidate `0x2424` received Meshtastic only. If reception is poor on your hardware, build `thinknode_m1_meshcore_rxtest` to confirm the MeshCore side works on its own sync word, then treat the hybrid value as the variable.

## How it works

1. The radio receives with the hybrid sync word, so preamble and header detection accept either network.
2. A candidate MeshCore frame is trial-decrypted with our Meshtastic channels first. If it decrypts, it goes through the normal Meshtastic path.
3. Otherwise it is parsed as MeshCore and routed: floods are relayed, direct and TRACE frames forwarded when we are on the path, group and direct text delivered to the client if we hold the key.
4. Transmissions use the sync word of the protocol that owns the frame.
5. A service thread handles the repeater identity, ADVERTs and discovery replies.

Full implementation notes, wire formats, threading and failure modes: **[docs/meshcore.md](docs/meshcore.md)**.

## Status

Meshtacore is experimental. This is what has been verified and what has not.

Verified:

- Hybrid receive of both networks on a ThinkNode M1.
- The firmware running on ThinkNode M1, GAT562, SenseCAP T1000-E and Heltec V3.
- Group text and direct messages on air against a MeshCore companion, in both directions.
- Relay and forwarding behaviour covered by the native tests.

Not verified yet:

- Hybrid sync word packet loss and sensitivity over a long run. The value was measured for reception, never for loss.
- Other regions and modem presets.
- FSK and FLRC modulation, and the alternating receive on LR11x0 and LR2021.

If hybrid loss turns out too high on your hardware, the fallback is a second SX1262.

## Roadmap

- Measure hybrid sync word packet loss against a normal build over a long run.
- Test on more hardware, regions and presets.
- Administer MeshCore repeaters that run other firmware.
- Documentation upstream in the [meshtastic/meshtastic](https://github.com/meshtastic/meshtastic) docs repository.

## Tests

The MeshCore work is covered by `test/test_meshcore_repeater` and `test/test_meshcore_companion`, plus the MeshCore channel and interoperability vectors.

```bash
./bin/run-tests.sh
```

The suite reports GREEN (0), RED (1), AMBER (2) or FILTERED (3). Run the full suite before trusting a filtered one: filtering removes the suites that create shared state for later tests.

## Contributing

Work happens on the `main` branch. Open issues and pull requests on this fork. Before proposing a change, run `./bin/run-tests.sh` and `trunk fmt`; the repository rejects unformatted code.

## Related projects

- [ZephtaCore](https://xejarque.github.io/ZephtaCore/). Firmware. It starts from ZephCore, compatible with MeshCore, and adds Meshtastic. It can host a BBS inside the repeater.
- [MeshtaCore for Android](https://xejarque.github.io/nexus-android/). Phone app. Messages, nodes and map for both networks, with radio diagnostics and repeater administration.
- [RemoteTerm](https://xejarque.github.io/Remote-Terminal-for-MeshCore/). Web server. Leave the radio at home and use it from the browser. This fork understands both firmwares.
- [ZephBBS](https://xejarque.github.io/zephbbs-app/). Graphical app for the BBS over radio: boards, mail and games. It has a demo in the browser.
- [zbbs](https://xejarque.github.io/zephbbs-cli/). The same BBS from a terminal window.

Meshtacore or ZephtaCore? Both speak both networks. Meshtacore works with the Meshtastic app and ZephtaCore with the MeshCore one.

## Credits

Meshtacore builds on four projects:

- **[Meshtastic firmware](https://github.com/meshtastic/firmware)**: the base firmware, radio abstraction, module system and client protocol.
- **[Jentastic/Nexus](https://github.com/derpyspike/jentastic)**: the soft-fork this repository descends from, including the Nexus module and its remote administration tooling.
- **[MeshCore](https://github.com/meshcore-dev/MeshCore)**: the protocol implemented here, including frame format, encryption, ADVERTs and companion behaviour.
- **[ZephCore](https://github.com/liquidraver/ZephCore)**: the MeshCore Zephyr port. The relay's contention tracking, channel access, twin guard, adaptive CAD and queue ordering, and the companion's route memory, follow its design (1.19.0), and parts of the implementation were adapted from it under its MIT license ([LICENSES/MIT-ZephCore.txt](LICENSES/MIT-ZephCore.txt)).

## License and attribution

Meshtacore is a fork of [Meshtastic firmware](https://github.com/meshtastic/firmware) 2.8.3 with the Jentastic/Nexus additions. Its code is licensed per file:

- Inherited Meshtastic code, which has no license tag, is under the [GNU General Public License v3.0](LICENSE-GPL).
- Nexus, the MeshCore relay and companion code, and the scripts that accompany them are under the [GNU Affero General Public License v3.0](LICENSE). Each such file starts with `SPDX-License-Identifier: AGPL-3.0-only`.
- Code adapted from ZephCore is also under the MIT License. Its notice is in [LICENSES/MIT-ZephCore.txt](LICENSES/MIT-ZephCore.txt).

[LICENSES/README.md](LICENSES/README.md) lists every license and third-party component in the tree.

Meshtastic and MeshCore are independent projects with their own trademarks and communities. Meshtacore is not affiliated with or endorsed by either. MeshCore protocol details follow [meshcore-dev/MeshCore](https://github.com/meshcore-dev/MeshCore).

---

## About Meshtastic

This firmware keeps the full Meshtastic feature set. Meshtastic is an open-source LoRa mesh networking project for long-range, low-power communication without internet or cellular infrastructure, supporting ESP32, nRF52, RP2040/RP2350 and Linux devices. It provides text messaging, location sharing and telemetry over a decentralised mesh.

- [Meshtastic website](https://meshtastic.org)
- [Meshtastic documentation](https://meshtastic.org/docs/)
- [Building instructions](https://meshtastic.org/docs/development/firmware/build)
- [Flashing instructions](https://meshtastic.org/docs/getting-started/flashing-firmware/)

Meshtastic® is a registered trademark of Meshtastic LLC.
