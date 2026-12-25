# How the MeshCore bridge works

This document describes the MeshCore implementation in Meshtacore: how a single SX126x listens to two protocols, how an incoming frame is classified, and what the repeater and the Meshtastic client bridge do with it.

The work lives in the `main` branch and is experimental. See [Status](../README.md#status) in the README for what has and has not been verified.

## Contents

- [Build surface](#build-surface)
- [Radio layer](#radio-layer)
- [Receive pipeline](#receive-pipeline)
- [Frame format](#frame-format)
- [Flood relay](#flood-relay)
- [Direct, TRACE and CONTROL](#direct-trace-and-control)
- [Identity and ADVERTs](#identity-and-adverts)
- [Client bridge: group text](#client-bridge-group-text)
- [Client bridge: direct messages](#client-bridge-direct-messages)
- [Client bridge: route reports](#client-bridge-route-reports)
- [Threads, timers and coexistence](#threads-timers-and-coexistence)
- [Persistence](#persistence)
- [Limits and known failure modes](#limits-and-known-failure-modes)
- [Tests and debugging](#tests-and-debugging)
- [Code map](#code-map)
- [ZephCore base](#zephcore-base)

## Build surface

Every MeshCore feature is compiled in by default; pass `-D<flag>=0` to opt out. The release environment `thinknode_m1_meshcore` builds all of them:

| Flag                                     | Enables                                                                    |
| ---------------------------------------- | -------------------------------------------------------------------------- |
| `MESHTASTIC_ENABLE_MESHCORE_SNIFFER`     | Frame parsing and RX classification. Everything else requires it.          |
| `MESHTASTIC_ENABLE_MESHCORE_RELAY`       | Flood and direct forwarding.                                               |
| `MESHTASTIC_ENABLE_MESHCORE_COMPANION`   | `MC:` channel bridge, direct messages, contacts.                           |
| `MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC` | The SX126x, LR11x0 and LR20x0 hybrid receive sync word.                    |
| `MESHTASTIC_MESHCORE_RX_SYNCWORD`        | Value written to the sync word register while receiving. Default `0x14B4`. |

Dependencies are enforced with `#error` in `src/configuration.h`: relay, companion and hybrid sync all require the sniffer, and the companion requires the radio's raw TX path.

## Radio layer

### Hybrid receive

Meshtastic transmits with sync word `0x2B`; MeshCore uses RadioLib's private sync word `0x12`. The SX126x compares the received sync word at the register level, packed nibble-wise together with its control bits:

- Meshtastic: register `0x24B4` (sync word `0x2B`, control bits `0x44`).
- MeshCore: register `0x1424` (sync word `0x12`, same control bits).
- Hybrid receive: register `0x14B4`, which combines MeshCore's first nibble with Meshtastic's second.

`0x14B4` was measured SX1262 to SX1262 and receives both networks. The mirror candidate `0x2424` received Meshtastic only. The hybrid register is therefore a bench-verified value, not a protocol guarantee: reception quality is expected to depend on the radio and the preset, and packet loss has not been measured yet.

The register is written by `SX126xInterface::applyReceiveConfig()`, which every RX arm goes through (`startReceive()` and the readout task's re-arm), immediately before the radio is armed for RX. `setSyncWordRegister()` performs the nibble split; it exists because RadioLib's public API only accepts a sync word plus control bits, not the raw register value.

LR11x0 (LR1110, LR1120, LR1121) and LR20x0 (LR2021) take an 8-bit LoRa sync word. Both drivers use continuous RX (`RX_TIMEOUT_INF`); neither calls `SetRxDutyCycle`.

When `MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC` is enabled and the host runs `MESHTASTIC_RX_READOUT_TASK`, compatible LoRa profiles use dynamic preamble-triggered dual RX on the main detector (`src/mesh/LrDualSync.h`):

- Eligibility: hybrid sync ON, LoRa active (not FSK/FLRC), Meshtastic sync word `0x2B` (no custom `/mtc SYNCWORD` override), MeshCore sync word `0x12`, Meshtastic preamble `16`, `5 <= SF <= 8` (MeshCore preamble `32`), and valid bandwidth (`bw > 0` kHz, `<= 2000` kHz).
- RX idles on `0x2B` with `PREAMBLE_DETECTED` routed to the radio IRQ pin alongside `RX_DONE`.
- On a bare preamble (no valid header or terminal IRQ), the readout task clears `PREAMBLE_DETECTED`, waits `switchUs`, switches to `0x12` if no valid header arrived, holds `0x12` for `holdUs`, and restores `0x2B`. Timing scales from ZephtaCore's SF7 / BW 62.5 kHz measurement (`Ts = 2^SF * 10^6 / BW_Hz`): `switchUs = round(40000 * Ts / 2048)` and `holdUs = round(62000 * Ts / 2048)` (40 ms / 62 ms at SF7 / 62.5 kHz; 20 ms / 31 ms at SF7 / 125 kHz; 80 ms / 124 ms at SF8 / 62.5 kHz).
- Duplicate preambles during an active window are ignored. A valid header during the wait cancels the switch. A valid header during hold defers restoring `0x2B` until the frame ends. A stale `HEADER_ERR` alongside `HEADER_VALID` does not trigger a premature restore, and one left beside a new preamble is cleared.
- A busy CAD before transmitting does not hand the radio to a CAD receive, which has no preamble interrupt: the scan exits to standby and dual RX is armed again, as in ZephtaCore. The CAD calibration probe keeps the handoff and listens on `0x2B`.
- After handling a preamble, the readout task checks for a concurrent `RX_DONE` on the same interrupt line. Readout ends each captured frame once. Resuming continuous RX after delivery preserves the next frame's sync window.
- Any TX, CAD, standby, sleep, reconfigure, AGC reset, or re-init cancels pending transitions. Failed `setSyncWord()` or `setPreambleLength()` writes in `applyReceiveConfig()`, `startReceive()`, `rearmReceiveFromTask()`, or dynamic sync transitions mark RX offline rather than leaving software claiming the wrong word. A failed dynamic transition also wakes the radio thread, which restarts RX at once; an RX armed at TX_DONE whose word then failed is restarted, not adopted. The periodic maintenance stays as the fallback.
- A preamble still latched when `isActivelyReceiving()` or `checkRxDoneIrqFlag()` reads the flags is handed to the readout task, not cleared: clearing it would lose the sync window. Only `checkStaleRxFlags()` clears one, after a maximum packet time.
- LR2021 side detectors (`src/mesh/LR2021Interface.cpp`) keep their own configured `syncWord` (`0x2B` or operator override) and are not switched dynamically.

For incompatible profiles (including SF >= 9 where both preambles are 16 symbols, custom sync words or preambles, alternate modems, or hosts without the readout task), both families fall back to static hybrid RX: `0x1B` by default (Meshtastic first, `MESHTASTIC_LR11X0_MESHCORE_RX_SYNCWORD` / `MESHTASTIC_LR20X0_MESHCORE_RX_SYNCWORD`), or `0x22` with `/mtc MESHCORE HYBRID MC` (`MESHTASTIC_LR11X0_MESHCORE_FIRST_RX_SYNCWORD` / `MESHTASTIC_LR20X0_MESHCORE_FIRST_RX_SYNCWORD`). `/mtc SAVE` keeps the fallback priority. `HYBRID INFO` and `MESHCORE INFO` report `dynamic 0x2B->0x12` when dynamic dual RX is active.

`/mtc MESHCORE HYBRID OFF` puts the plain Meshtastic sync word back on SX126x, LR11x0 and LR20x0 and re-arms RX. While it is off the radio does not hear MeshCore at all. The switch lives in RAM: a reboot turns hybrid receive on again.

### Transmit

`SX126xInterface::configHardwareForSend()` picks the sync word per frame:

- raw MeshCore frames (`isRawSending()`) go out with `0x12`;
- Meshtastic packets go out with `0x2B`.

MeshCore receivers also expect a longer preamble at low spreading factors: `32` symbols at SF8 and below, `16` above. The driver sets it for a raw frame and restores the Meshtastic preamble in `startReceive()`, because the SX126x RX duty cycle is sized from it.

The relay never mixes the two paths: `sendRawFrame()` refuses to start while the Meshtastic TX path is active, and the caller performs listen-before-talk first.

## Receive pipeline

The interception point is `RadioLibInterface::handleReceiveInterrupt()`. A MeshCore frame has no Meshtastic `PacketHeader`, so the bytes cannot be interpreted as Meshtastic first.

1. `MeshCoreRepeater::looksLikeMeshCoreFrame()` parses the bytes and applies three tests:
   - header validity: payload version 0, a known payload type, a valid path length byte, path and payload within MeshCore's limits;
   - payload shape: encrypted payload types must carry a 2-byte MAC followed by whole 16-byte AES blocks. A random Meshtastic frame passes this about one time in sixteen;
   - Meshtastic veto: if bytes 0..3 or 4..7 decode to our own NodeNum, the frame is Meshtastic by near-certainty and is never swallowed.
2. `isMeshtasticOnOurChannels()` trial-decrypts the payload with our channel keys (`decodesOnOurChannels()` in `Router.cpp`). A frame that decrypts and decodes as a Meshtastic `Data` message is Meshtastic, whatever it looked like.
3. Only a frame that passes both is handled as MeshCore: `meshCoreCompanion.handleFrame()` first, then `meshCoreRepeater.handleReceivedFrame()`. It never reaches the Meshtastic router.

This ordering is why Meshtastic broadcast traffic and any unicast to or from this node cannot be misclassified. The known ambiguous case is a Meshtastic unicast between two other nodes whose bytes happen to parse as MeshCore; it may be sniffed or relayed instead of routed. Broadcasts and local unicasts are excluded, and the payload-shape test makes the remaining window small.

## Frame format

MeshCore's on-air frame, as parsed by `MeshCoreRepeater::parse()`:

| Field       | Size         | Notes                                                                 |
| ----------- | ------------ | --------------------------------------------------------------------- |
| Header      | 1            | route type in bits 0-1, payload type in bits 2-5, version in bits 6-7 |
| Transport   | 0 or 4       | two 16-bit codes, present only for the transport route types          |
| Path length | 1            | hash size minus one in the top 2 bits, hop count in the bottom 6      |
| Path        | count x size | one hash per repeater the frame crossed                               |
| Payload     | up to 184    | type-specific, see below                                              |

Route types: `0` transport flood, `1` flood, `2` direct, `3` transport direct. Path hash sizes are 1 to 3 bytes, path bytes are capped at 64, and path mode 3 is reserved.

Payload types used by this implementation:

| Type | Name      | Used for                                               |
| ---- | --------- | ------------------------------------------------------ |
| 0x02 | TXT_MSG   | direct text                                            |
| 0x03 | ACK       | direct message acknowledgement                         |
| 0x04 | ADVERT    | signed node announcement                               |
| 0x05 | GRP_TXT   | group text                                             |
| 0x08 | PATH      | return path, can carry an ACK as an extra block        |
| 0x09 | TRACE     | route discovery with per-hop SNR                       |
| 0x0A | MULTIPART | fragmented message; only ACK forwarding is implemented |
| 0x0B | CONTROL   | neighbour discovery request and response               |

## Flood relay

### Deduplication

`hashFrame()` is FNV-1a over the payload type and the payload only. It deliberately excludes the path: MeshCore appends a hop hash at every forward, so hashing the whole frame would make every path variant look new and re-broadcast it. TRACE is the exception and includes its path length byte, because a TRACE may legitimately pass the same node twice.

Seen hashes live in a fixed ring of 160 entries with no time expiry (`MeshCoreDedup`), matching MeshCore's own table. A copy arriving late over a slow spreading factor must still be recognised. A hash is remembered when the frame is queued, not when it is heard: a frame dropped because the queue was full or the path was full can still be relayed if it arrives again. If a queued frame is evicted, its hash is forgotten for the same reason.

### What is forwarded

Only payload types MeshCore itself floods are relayed: ACK, REQ, RESPONSE, TXT_MSG, PATH, ANON_REQ, GRP_TXT, GRP_DATA and ADVERT, each with the minimum payload MeshCore requires. TRACE, MULTIPART, CONTROL and RAW_CUSTOM are not flood-forwarded.

Additional bounds:

- a flood is dropped once its path holds `flood_max` hops (64 by default), an unscoped flood (no region) once it holds `flood_max_unscoped` (64), and an ADVERT once it holds `flood_max_advert` (8); `/mtc MESHCORE FLOODMAX` changes the three;
- a flood scoped to a region is relayed only when its transport code matches a region of ours that allows floods: with no regions configured, none is;
- any flood whose next path would exceed 64 bytes is dropped;
- our own ADVERT coming back is dropped;
- forwarding is disabled for a `CLIENT_MUTE` role or `rebroadcast_mode = NONE`, the same policy as Meshtastic's own relay.

With an identity installed, the relay appends its own path hash (the public key prefix) to the forwarded frame, so MeshCore receivers can show the route. Without an identity, the frame is relayed byte-for-byte.

### Forward delay

The relay follows ZephCore 1.19.0 (`Mesh::computeForwardDelay`, `LbtBackoff.h`): every forward waits one listen-before-talk slot draw, counted from the end of the reception that carried the frame.

```
slot   = ceil((CAD symbols x 2^SF / BW + 3 ms) / 1 ms), at least 10 ms
window = clamp(2 x est + 2, 10, 64) slots     (10 until est has 4 samples)
delay  = slot x random(1..window) - time since the reception ended
```

`est` is the contention estimate (`MeshCoreContentionTracker`): an EMA of the copies of each forwarded flood heard from other nodes, which neighbours share. It decays by at least one step while the relay is idle, so it always settles. A node's own refusals never widen its window: only the loser would widen it, and that halves its chance in the next gap.

Replies to a discovery request keep MeshCore's spread of `4 x random(0..5 x airtime / 2)`. `/mtc MESHCORE TXDELAY` prints the estimate, the window and the slot.

### Queue and channel access

The queue holds 8 frames. Priority order:

1. routed traffic (direct forwarding), and flooded ACK and PATH frames (ZephCore 1.19.0: a late ACK is worth less than a late text);
2. our own frames (ADVERT, discovery reply, client text, ACK, path return);
3. other floods, ordered by hop count, fewest hops first.

When the queue is full, a new frame may evict the worst queued flood if it ranks above it. Routed traffic and our own frames are never evicted; a new own frame can evict a flood, but never another own frame. A flood that has waited longer than 10 s without going out is dropped and its hash forgotten; one a busy channel has refused is kept until `cad.ceiling` has had its chance to force it out. A frame the radio can never send (transmit disabled) is dropped, and a direct message in it is reported failed.

Channel access is ZephCore's dispatcher (`MeshCoreChannelAccess`):

- **Global hold.** A busy channel or a radio that is receiving holds every MeshCore transmit, not only the frame that found it busy. The hold ends one slot draw after the reception it deferred to ended. A refused frame keeps its place in the queue.
- **Final gate.** Right before the frame goes to the radio, a reception in progress or a radio that is not ready refuses it, as a busy CAD does.
- **CAD error.** A scan that fails is no verdict: the frame is retried in place one slot draw later, and the busy streak and `cad.ceiling` are left alone. MeshCore never transmits without a verdict.
- **`cad.ceiling`.** A frame that a busy channel has held back for `CEILING` seconds (5-59, default 15) goes out without listening; a reception in progress still holds it. `/mtc MESHCORE CEILING` sets it.
- **Counters.** `/mtc MESHCORE LBT` prints `streak:…ms max:…ms ref:… ceil:… clr:… busy:…(…%) rx:… err:… gate:… slot:…ms cad:…s`: the current run of refusals and the longest one, refusals since the last clear transmit, sends past the ceiling, clear and busy CADs, busy verdicts followed by a reception, driver errors, gate refusals, the slot and the CAD length. `LBT CLEAR` resets them.

Holds are kept as a start and a length, never as an absolute deadline, so no stamp ages into the wrong half of the 32-bit clock (ZephCore's "silent after 25 days" bug). Meshtastic packets keep their own contention window and never touch this hold. Nor does a transmission hold the MeshCore queue back afterwards (ZephCore 1.19.0 dropped that hold-off), so a MeshCore frame can follow one of ours, Meshtastic or MeshCore, after nothing but its own slot and CAD.

### Twin guard

LoRa's CRC lets some errors in the last bytes of a frame through. Such a copy hashes as a new packet, and the whole mesh used to re-flood it. The twin guard (ZephCore 1.19.0, `MeshCoreTwinGuard`) refuses a flood whose payload has the type and length of one forwarded in the last 60 s and differs from it in 1 to 24 bits, when the forwarded one was heard at least twice on paths without this node. Only encrypted types are checked (REQ, RESPONSE, TXT_MSG, GRP_TXT, GRP_DATA, ANON_REQ and PATH): two genuine packets are never that close. `/mtc MESHCORE TWIN [ON|OFF]` switches it and prints how many copies it refused.

### Adaptive CAD

The detection threshold (`detPeak`) of the MeshCore listen-before-talk scan is learnt, as ZephCore 1.19.0 does it (`MeshCoreCadController`, `MeshCoreNoiseFloorEstimator`, `MeshCoreAdaptiveCad`). Meshtastic's own CAD keeps its tables.

- **Base.** Each radio family has a base `detPeak` for the current SF, bandwidth and CAD length (`MeshCoreCadPeak`): Semtech's tables for SX126x and LR11x0, with ZephCore's measured rows below 125 kHz, and the datasheet's table for LR20x0. The controller learns an offset from it, -8 to +12.
- **Noise floor.** Every tick reads 8 RSSI samples while the radio is idle and folds their median into an EMA. A sample 6 dB or more below the floor is read again 10 ms later, and one below thermal noise (`-174 + 10 log10(BW)`) is dropped.
- **Probes.** Every 15 s (`PROBE`), on a quiet sample (floor + 7 dB), one CAD runs at a level near the operating offset. The reception that follows a detection says what it was: a packet (also a CRC error), a preamble or header that did not decode (a real but weak transmitter, not a false positive), or nothing (a false positive). On LR11x0 MeshCore's CADs (probes and listen-before-talk) end in standby and the reception is started by command: the one the chip's own CAD exit starts was measured deaf (ZephCore LLD 04 §13). Meshtastic's CADs are unchanged. Probes pause while the radio is on other settings (the alternate modem, or a beacon sent on its own).
- **Learning.** A safety rung backs off a level whose probes are nearly all busy; then a staircase looks for the knee where false positives start. `BUSYCAP` (default 15 %) caps the share of quiet-moment probes that may trip on faint signals. The tallies decay every 6 hours.
- **Starvation.** A minute of nothing but refusals relaxes the threshold one step: the detector, not the channel, is the likelier cause.

The offset and the base it was learnt against are saved in `/prefs/meshcore_config.bin` as soon as they change, without saving other settings changed without `SAVE`. A new spreading factor, bandwidth or base sets the offset back to 0 and clears the tallies. `/mtc MESHCORE CAD` prints `o:<offset> b:<base> peak:<detPeak> a:<auto> p:<probe s> cap:<busycap %> nf:<noise floor>` and, for each level probed, `probes/busy/false positives/packets/preamble only`.

## Direct, TRACE and CONTROL

### Direct forwarding

A direct frame is forwarded only when we are its next hop: the first path hash equals our public key prefix. The forward removes that hash (`Mesh::removeSelfFromPath` equivalent) and keeps the rest of the path. Direct traffic is never relayed by path-independence alone and is never flooded.

### TRACE

A direct TRACE carries the list of hashes to visit in its payload and collects one SNR byte per hop in its path field. When the next hash in the list is ours, the relay appends its own receive SNR, quantised as `snr x 4` in a signed byte, and forwards the frame unchanged otherwise. The path length byte grows by one. A trace this node sent is not forwarded again when it comes back with only our own hash left to visit.

### MULTIPART ACK

A MULTIPART frame whose low nibble is ACK is forwarded as a plain direct ACK, with the first path hop removed and the multipart counter stripped. The remaining-packet count in the high nibble adds `(remaining + 1) x 300 ms` to the delay so the ACK follows the rest of the sequence.

### Neighbour discovery

A zero-hop direct CONTROL frame carrying `NODE_DISCOVER_REQ` (0x80) is answered with `NODE_DISCOVER_RESP` (0x90) when the request filter includes our node type. Requests with a `since` timestamp are ignored because no modification time is tracked. Replies are rate-limited to 4 per 2 minutes, as in MeshCore's `simple_repeater`, and spread over a random delay widened by four because several repeaters answer the same request.

## Identity and ADVERTs

### Key material

The MeshCore identity is an Ed25519 key pair derived from a 32-byte seed stored in `/prefs/meshcore_identity.bin`. The seed is created from the hardware RNG on first use and written with `SafeFile`, which performs an atomic replace under the SPI lock (a bare write appends on nRF52 LittleFS). A seed whose derived public key starts with `0x00` or `0xFF` is rejected, because those are reserved 1-byte path hashes, and a fresh key is generated.

Without a filesystem the seed cannot be persisted: the key is recreated on every boot, which changes the MeshCore identity and invalidates direct-message contacts.

### ADVERT layout

```
header (0x04 << 2 | route)
path_len
public key (32)
timestamp (4, little-endian)
signature (64)
app data:
  flags (1)      node type in the low nibble, 0x80 when a name follows
  name (optional)
```

The signature covers `public key || timestamp || app data`, exactly the bytes MeshCore verifies. `buildAdvert()` produces either a flood ADVERT or a zero-hop direct one (`route = DIRECT`, empty path, like `Mesh::sendZeroHop`); the schedule only sends floods.

The announced node type follows the Meshtastic role: `ROUTER`, `ROUTER_LATE` and `REPEATER` advertise as repeaters, every other role advertises as a chat node, which is what MeshCore applications will start a conversation with.

### Relay alias

A node that relays while its main key announces itself as a chat node signs the hop it appends to the path with a second Ed25519 key, the _relay alias_: `SHA256("meshtastic-meshcore-relay" || seed || attempt)`, derived from the stored seed and never written anywhere (the attempt counter only moves when MeshCore would reject the derived key). MeshCore applications name a path hop only from a contact they hold as a repeater, so the alias also sends a repeater-typed ADVERT, with the same name plus ` (relay)`, in the same slot as the main flood. Without it the hop shows as an unknown repeater and the key prefix; with it the hop resolves to the node's name while the chat identity stays in the clients' contact list. A repeater-typed main identity (`ROUTER`, `ROUTER_LATE`, `REPEATER`) needs no alias, and a node that does not relay (`CLIENT_MUTE`, or rebroadcast `NONE`) derives none.

Direct frames and traces whose next hop is the alias are forwarded like any other (a hop naming the main key still is, because a peer messaging the chat contact addresses us by it); the alias only claims a hop while it is announced. An own alias ADVERT heard back is neither relayed nor learned as a contact. Neighbour discovery answers with the alias for a repeater request and with the main key for a chat one, so a filter covering both gets two replies and spends two slots of the shared rate limit (four replies per two minutes).

The alias is a repeater persona only: direct messages addressed to it are not answered (the companion reads only the main key), so a MeshCore client that logs in to the ` (relay)` contact gets no reply. Use the chat contact to message the node.

### Scheduling

A dedicated thread runs the advert and housekeeping service:

- identity is loaded about 5 seconds after boot;
- the first ADVERT is a flood 3 minutes after boot, then every 12 hours;
- every ADVERT is a flood: it reaches the direct neighbours too, and it is the only kind worth the airtime;
- when a relay alias is in use, its ADVERT is queued on the next tick, once the main one is on air; it bypasses the 12-hour deadline while pending, and gives up after three failed queue attempts, a minute apart, until the next slot;
- an ADVERT is postponed while there is no valid wall-clock time, because MeshCore clients order adverts by timestamp;
- the name is the Meshtastic owner long name, with a `Meshtastic-xxxx` fallback when the owner is empty.

Signature handling is deliberately placed at the last moment. Flooded ADVERTs are not verified on receipt; verification runs in `takePendingFrame()`, just before transmission and while the radio is still listening, because an Ed25519 verification takes long enough to deafen the receiver. A bad signature drops the frame and the next one is tried. The companion additionally verifies ADVERTs before learning a contact.

## Client bridge: group text

### Channels

A Meshtastic channel is a MeshCore group channel when it is enabled and its name starts with `MC:`. Its PSK must be 16 or 32 bytes. A 32-byte key whose second half is all zeroes is treated as a 16-byte key, matching MeshCore's representation.

On a fresh install, `Channels::initDefaults()` seeds three secondaries: `MC:Public`, `MC:#test` and `MC:#bot`. Existing channels are never overwritten, so user preferences win.

### Channel hash and encryption

The 1-byte channel hash is the first byte of `SHA-256(effective key)`. Group text is AES-128 in ECB-style block encryption, with a 2-byte MAC derived from `HMAC-SHA256(secret, ciphertext)`.

Frame layout:

```
header (GRP_TXT, route flood)
path_len
channel hash (1)
MAC (2)
ciphertext (whole 16-byte blocks)
```

Plaintext layout:

```
timestamp (4, little-endian)
text type (1)        0 = plain
body                 "sender: text"
```

The body is limited to 160 bytes including the `sender: ` prefix, and truncation respects UTF-8 boundaries. The sender name comes from the Meshtastic owner; if that is empty, the short name is used, then the literal `Meshtastic`.

### Outbound

`MeshService::sendToMesh()` intercepts a broadcast text on an `MC:` channel before the Meshtastic path:

1. it obtains the effective key from the channel;
2. it requires a valid wall-clock time, because MeshCore timestamps are wall-clock;
3. it encodes a `GRP_TXT` flood with a strictly increasing timestamp, so two texts sent in the same second still encrypt differently and are not dropped as duplicates;
4. it queues the frame through `queueMeshCoreFrame()`, which applies the same duty-cycle guard as Meshtastic TX;
5. it reports a local implicit ACK to the client, because MeshCore peers cannot acknowledge a Meshtastic packet.

Any other port number on an `MC:` channel is dropped: sending it would put non-MeshCore traffic on the air encrypted with the MeshCore key.

### Inbound

`MeshCoreCompanion::handleFrame()` tries every `MC:` channel, comparing the frame's channel hash against a cached per-channel hash before doing HMAC and AES work. A matching frame is decrypted and injected into the Meshtastic router as a `TEXT_MESSAGE_APP` broadcast on that channel, so the client renders it alongside Meshtastic traffic.

The sender is presented as a synthetic node:

- a contact with that name becomes the contact's node, messagable and carrying its public key;
- otherwise a node number is hashed from the sender name (`0x4D` prefix), moved on while a contact renamed since holds it under another name, so nobody is shown as somebody else;
- a body without a `sender: ` prefix falls back to the generic `MeshCore` node (`0x4D430001`, unmessagable).

Hop fields map the MeshCore path length to Meshtastic hops (cap 7). SNR and RSSI are attached only for zero-hop frames, because clients show signal strength only for direct traffic.

## Client bridge: direct messages

### Key exchange

MeshCore direct messages use ECDH over the Ed25519 identities, not over separate X25519 keys. `sharedSecret()` performs the conversion:

- the peer's Edwards `y` is mapped to a Montgomery `u` with `u = (1 + y) / (1 - y)`;
- our scalar is the clamped first half of `SHA-512(seed)`;
- `Curve25519::eval()` produces the shared secret and weak points are rejected.

This path depends on the XEdDSA field arithmetic being compiled in. On a build with `MESHTASTIC_EXCLUDE_XEDDSA`, `sharedSecret()` returns false and direct messages are unavailable.

### Contacts

Contacts are learned from signed ADVERTs. Only named chat nodes are accepted: repeaters and rooms are infrastructure, not people to message. A known contact with an unchanged name only refreshes its LRU stamp and skips the signature check; anything new is verified first.

The RAM table holds 32 entries and evicts the least recently used. Each entry keeps the public key, name, node number, cached shared secret and LRU stamp. Node numbers are hashed from the public key with the `0x4D` top byte, and collisions are moved on.

The 16 most recently used contacts are persisted, because flash space and write endurance matter more than a complete history. Contacts reach the client as synthetic nodes with `is_unmessagable = false` and the MeshCore public key in the node's key field, which is what makes the client offer a direct message.

### Outbound

`MeshService::sendToMesh()` recognises a text addressed to a node that is a known contact and calls `sendDirectText()`:

1. the shared secret is derived and cached;
2. the timestamp is strictly increasing;
3. the text is cut to 160 bytes on a UTF-8 boundary;
4. a pending entry (8 slots) keeps the text, the timestamp and the Meshtastic packet id;
5. the first attempt is encoded and queued.

Frame layout:

```
header (TXT_MSG, flood or direct)
path_len
path                     direct only: the route to walk
destination hash (1)     first byte of the peer's public key
source hash (1)          first byte of our public key
MAC (2)
ciphertext
```

Plaintext:

```
timestamp (4, little-endian)
flags (1)                text type in bits 2-7, send attempt in bits 0-1
text
```

The ACK hash is the first 4 bytes (little-endian) of `SHA-256(timestamp || flags || text || sender public key)`. A MeshCore peer answers a flood with a `PATH` frame that carries the route back and the ACK, and a direct message with a plain `ACK` frame. MeshCore's ACK is 6 bytes (the hash, an attempt byte and a random byte); any ACK of at least 4 bytes is read. The hash covers the text as sent: broken UTF-8 is repaired only in what the client is given.

**Attempts.** In MeshCore the app sends a message again; the Meshtastic app does not, so the companion does it the way the MeshCore app does (`MeshCoreDmRetry`): up to 3 attempts with the same timestamp and the attempt number in the flags. While a route is known, the first two go over it and the last floods, after the route is forgotten. With no route, all three flood. Each attempt waits, counted from when its frame goes on air, `500 + 24 x airtime` ms for a flood (ZephCore 1.19.0; MeshCore waits 16 airtimes) or `500 + (6 x airtime + 250) x (hops + 1)` ms over a route. An attempt the radio will not queue (duty cycle, full queue) does not count: it is offered again every 5 s, and the message fails after 12 refusals in a row. An ACK of any attempt reports `Routing` success. A message a repeater was heard relaying stops quietly after the last attempt; any other reports `MAX_RETRANSMIT`. Giving up ends the retries, not the wait: the message is kept for 10 minutes (`LATE_ACK_WINDOW_MS`), and an ACK arriving in that time still reports success, over a failure or a relay report already sent. If the pending table is full, a message given up on makes room first; failing that, the oldest one still waiting is resolved the same way.

**Routes.** A path return from a contact teaches the route to it (`outPath`, saved with the contact). As in ZephCore 1.19.0, a route that carried an acknowledged message is kept when a later path return brings another one (`MeshCoreRouteHold`, 8 contacts). It lets the route go after two direct messages in a row get no ACK, when the last attempt forgets it, or when the contact sends a text again because it missed our ACK. A path return carries a RESPONSE, an ACK or the 0xFF filler; anything else is refused. There is no manual reset: the route is released only by the rules above.

**Path replies.** As in MeshCore, a flooded path return is answered with ours, sent directly over the route it brought; the other flood copies of it are ignored. A flooded ACK from a contact we hold a route to means it may never have got our path: ours is sent again over our route, 3 s later.

### Inbound

An incoming `TXT_MSG` is ours when its destination hash equals the first byte of our public key. The source hash is only 1 byte, so several contacts can share it; the MAC decides which shared secret decrypts the frame. After 4 datagrams that no contact with that source hash can read, one is tried only every 10 s or so until the 5-minute window ends (`MeshCoreMacFailThrottle`). On success the text is injected into the router as a direct text from that contact (once: further attempts at it are only acknowledged again), its LRU stamp is refreshed, and it is acknowledged as `BaseChatMesh::onPeerDataRecv` does:

- a flooded text gets a flooded path return carrying the route the text took and the ACK, so the sender learns the route back;
- the first repeat of a text already received (same sender, timestamp and text: the sender missed our ACK) gets a flooded ACK, and our route to the sender is no longer held (`MeshCoreTextRepeats`);
- any other direct text gets an ACK over our route to the sender, or a flooded one when there is none.

Text with a non-plain type is ignored.

The hop count shown comes from a flood. A routed text arrives with its path used up, so the distance measured before is kept, and `.path` and the ping reply say `por ruta` / `via route` instead of direct. What the node writes in a contact's name (delivery reports, `.path` and `..trace` replies) carries that same distance.

## Client bridge: route reports

With `MESHTASTIC_MESHCORE_PATH_COMMAND` built in, each route a text is heard by (a received text and its later copies, or the repeats of a text we sent) goes to the client as a `PRIVATE_APP` packet from our own node. Nothing goes on air. Reports are made only while a client is connected, never queued for later, and are dropped while the queue to the phone is down to its last quarter. A client that does not know them ignores them.

| Field      | Bytes            | Content                                  |
| ---------- | ---------------- | ---------------------------------------- |
| Magic      | 4                | `MCRT`                                   |
| Version    | 1                | `1`                                      |
| Packet id  | 4                | id the client knows the text by, LE      |
| Route type | 1                | MeshCore route type                      |
| Hash size  | 1                | bytes per path hash                      |
| Hop count  | 1                | repeaters crossed; 0 on a routed text    |
| SNR        | 1                | signed, in quarter dB                    |
| RSSI       | 2                | signed, dBm, LE                          |
| Path       | hops x hash size | one hash per repeater, in crossing order |

## Nexus commands

`/mtc MESHCORE` (alias `MCORE`) reads and sets the MeshCore settings. A change is volatile until `/mtc SAVE`, which writes `/prefs/meshcore_config.bin`. With `REQ_SIG` off, any Nexus channel can change them and the reply says so.

| Command                                                                                                    | Effect                                                                                                                                                                                                      |
| ---------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `INFO`                                                                                                     | Relay mode, node type, alias, ADVERT period and time to the next one, path hash size, flood limits and the hybrid sync state.                                                                               |
| `RELAY [ON\|OFF\|AUTO]`                                                                                    | Whether MeshCore floods are relayed. `AUTO` follows the Meshtastic role and rebroadcast policy.                                                                                                             |
| `ADVERT [1-168\|NOW]`                                                                                      | Flood ADVERT period in hours, or a flood ADVERT now (at most one every 10 minutes).                                                                                                                         |
| `PATHSIZE [1-3\|DEFAULT]`                                                                                  | Bytes of path hash that each repeater appends to a flood this node originates. Default 2.                                                                                                                   |
| `FLOODMAX [<any> <unscoped> <advert>\|DEFAULT]`                                                            | Hops a flood may have crossed before it is not relayed, each 1-64. Default `64 64 8`.                                                                                                                       |
| `IDENTITY` (alias `ID`)                                                                                    | Node id, type, name and public key; with a relay alias, its first four bytes.                                                                                                                               |
| `HYBRID [ON\|OFF\|MC\|MT]`                                                                                 | Hybrid receive sync word. `ON`/`OFF` is RAM only (`OFF` does not hear MeshCore until reboot); `MC`/`MT` picks which network comes first on LR11x0/LR20x0, kept by `SAVE`.                                   |
| `CEILING [5-59\|DEFAULT]`                                                                                  | `cad.ceiling`: seconds a busy channel may hold a frame back before it goes out without listening. Default 15.                                                                                               |
| `LBT [CLEAR]`                                                                                              | Listen-before-talk counters (see _Queue and channel access_); `CLEAR` resets them.                                                                                                                          |
| `TXDELAY`                                                                                                  | Contention estimate, slot window and slot of the forward delay.                                                                                                                                             |
| `TWIN [ON\|OFF]`                                                                                           | The twin guard, and how many damaged copies it refused. On by default.                                                                                                                                      |
| `CAD [AUTO ON\|OFF \| OFFSET -8..12 \| PROBE 10-255\|OFF\|DEFAULT \| BUSYCAP 1-90\|OFF\|DEFAULT \| RESET]` | The adaptive CAD: status, learning on or off, a fixed offset, probe interval, busy cap, or a fresh start.                                                                                                   |
| `RESET`                                                                                                    | Relay `AUTO`, default ADVERT period, 2-byte path hash, default flood limits, the firewall off (drop rules, `MCGAP`, `MCRATE`), `cad.ceiling` 15 s, twin guard on and the adaptive CAD back to its defaults. |

`HELP` lists the rest: `STATS`, `NODES`, `CONTACTS`, `REPEATERS`, `NODE`, `PATH`, `TRACE`, `SEND`, `DROP`, `UNDROP`, `DROPS`, `REGION`, `VECINOS`, `DESCUBRIR`, `FAV`, `KEY`, `PPING` and `PING`. `HELP`, `NODES`, `CONTACTS` and `REPEATERS` are longer than one reply and arrive paged (`P1:`, `P2:`…); over the air that is one message every 2 s, so ask for a long list from the node's own app.

`VECINOS` lists the nodes already known to be one hop away: contacts, then the node DB (whole names), then direct repeaters heard this boot that only the repeater table still holds (short names). `DESCUBRIR [5-60]` asks the network instead: it sends a zero-hop `NODE_DISCOVER_REQ` with a fresh random tag, collects the `NODE_DISCOVER_RESP` answers for the window (10 s by default), and then posts the listing as a second message using the same renderer as `VECINOS`. Each answer is also written into the MeshCore contact store, so `CONTACTS` and `VECINOS` see it afterwards; the write uses `upsertIfRoom()`, which never evicts - a full table turns the write away rather than dropping a contact the operator saved or messaged. Asking needs no identity key and works with the relay off (a `CLIENT_MUTE` node can scan); only answering needs an identity. A second scan is refused while one runs.

`FAV <hex_prefix> [ON|OFF]` keeps a contact across reboots by setting its `FAVORITE` flag, which is what the flash save order ranks first (see _Persistence_). The prefix is 1-4 bytes of the public key, written the way `DROP` takes it (`4d`, `!a1b2`, `0xA1B2`, `a1:b2`); a prefix matching more than one contact lists them instead of guessing. With no argument it lists the favourites already kept.

`MESHCORE PPING` (alias `MCORE PPING`) and `/mtc PPING` are independent: `PPING ON|OFF` under MESHCORE only switches the MeshCore ping channels (`MC:#bot`), and `/mtc PPING ON|OFF` only switches the Meshtastic public ping (`public_ping`). A MeshCore ping is answered whenever its channel is on, whatever `public_ping` says. The reporting settings (`RSSI`, `SNR`, `FREQERR`, `EMOJI`, `CMD`, `FLAGS`, `ALLOWDM`, `CHAN`, `HEX`, `GETHEX`) are one shared set, and the route line of a MeshCore reply prints only the metrics that are on. `HEADER` is the exception: the custom text is shared, but the mode it applies is per layer, so `MESHCORE PPING HEADER NONE` leaves the Meshtastic header where it was. A MeshCore reply ships with no header at all (`NONE`), since its first line already carries the hop count:

```
@[Ana] 2 hops
↓Montjuic RPT
↓Tibidabo RPT(-88/-3.2)
```

That is the shape ZephCore answers with: the sender first (none on a DM), one `↓name` line per hop (hex when no node claims it, `?` after a name several nodes share), and `(RSSI/SNR)` stuck to the last hop; a direct ping reads `@[Ana] direct (-88/-3.2)`. Meshtastic carries only the last relay: `@[Ana] 2 hops, last Montjuic, SNR -3.2 dB`. With `FREQERR` on, a `Δf` line closes the answer.
The `CMD` / `TRIGGER` value is the same trigger `/mtc PPING CMD` sets: any leading character is accepted (`.ping` works, there is no `/` requirement), the incoming text must match it exactly, it is at most 15 characters, and `MESHCORE PING <target>` sends it as the ping body.

## Threads, timers and coexistence

The radio notification slot is single and already carries Meshtastic RX/TX, so MeshCore work is isolated:

- `MeshCoreAdvertThread` runs identity loading, advert scheduling, contact persistence, the adaptive CAD's noise samples and probes, and the direct-message attempts, waking when the next of them is due and at least every 5 s;
- `MeshCoreRelayThread` is disabled while the queue is empty and is woken by RX activity, TX completion and the advert thread. While a raw frame is on air it polls every 100 ms to recover a lost TX-done;
- `maybeSendMeshCoreFrame()` performs listen-before-talk: it waits for the radio to be idle, runs channel activity detection, re-checks that a Meshtastic TX did not start during the scan, and only then transmits;
- a MeshBeacon holding the radio on another preset defers MeshCore TX;
- every raw frame is counted against the duty cycle, using the same effective duty-cycle guard as Meshtastic;
- `MESHCORE_TX_POLL_MS` and the global hold keep a raw frame from colliding with the normal TX path.

All time comparisons use `Throttle`, so deadlines survive the 32-bit `millis()` wrap.

## Persistence

| Path                           | Contents                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| ------------------------------ | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `/prefs/meshcore_identity.bin` | 32-byte Ed25519 seed, written atomically with `SafeFile`.                                                                                                                                                                                                                                                                                                                                                                                                         |
| `/prefs/meshcore_contacts.bin` | Magic `MCN`, version 4: the 16 contacts worth keeping (99-byte records), then the repeater table. Versions 3, 2 and the old `MCC` 1 still load.                                                                                                                                                                                                                                                                                                                   |
| `/prefs/meshcore_config.bin`   | Magic `MCF`, version 4 (versions 1-3 are still read): relay mode, ADVERT hours, path hash size, the three flood limits, the firewall, `cad.ceiling`, the twin guard and the adaptive CAD (switches, offset and the base it was learnt against); zero is the default. Written as version 3 while nothing version 4 added is set; the adaptive CAD saves its offset by itself, and from then on older firmware does not read the file and starts from the defaults. |

The repeater tail of version 4 is a count byte, the bytes of name a record holds, then the records oldest first: key prefix (3), type (1), node number (4), name, SNR in quarter dB and hops plus one. Version 3 records were 13 bytes (8 of name, no type or node number) and load as repeaters whose node number is learned again with their next advert. A name wider than the build keeps is cut on a UTF-8 boundary.

Contacts are saved at most once an hour and repeaters at most every 3 hours, only when a fingerprint over keys and names changes. Recency is not part of the fingerprint, so an ordinary ADVERT does not cause a flash write. On restore, records are loaded oldest first so the newest ends up most recently used.

### Where a MeshCore node lives

| Copy                                     | Holds                                                                                                                                                                                                        | Used for                                                                                                                       |
| ---------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ | ------------------------------------------------------------------------------------------------------------------------------ |
| Contact store (`MeshCoreNodeStore`)      | Chat nodes: whole key, name, route, position, flags. 16 on an nRF52 with a screen and a GPS, 30 to 350 elsewhere; the 16 best are saved.                                                                     | Sending and receiving DMs (the key gives the ECDH secret), ACKs, trace, ping, `CONTACTS`.                                      |
| Repeater table (`MeshCoreRepeaterNames`) | Repeaters: key prefix, node number, type, a short name (12 bytes on nRF52, 32 elsewhere), SNR, hops, when heard. 20 B plus the name an entry; 48 on the ThinkNode M1, 64 on other nRF52, more with more RAM. | Naming path hops (`.path`, `ping`, `trace`), `REPEATERS`, and direct repeaters in `VECINOS` once the node DB has evicted them. |
| Node DB                                  | Every MeshCore node the companion announces, with its whole name, marked `IS_MESHCORE`.                                                                                                                      | What the client sees. These copies are evicted before any Meshtastic node.                                                     |

On nRF52 (`MESHTASTIC_MESHCORE_VIEWS_IN_RAM_ONLY`) the node DB keeps MeshCore nodes in RAM only: `nodes.proto` leaves them and their satellites out unless the user starred or ignored them, a change to one does not trigger a save, and the warm tier never takes them. After a reboot contacts are announced again from their file and repeaters with their next advert; the client keeps every node it was sent meanwhile. A contact's star survives because the store gives it back the first time it sees the new node DB copy; from then on the client's star wins.

A relay built without the companion keeps its direct neighbours in the same compact table (40 entries, RAM only) and filters the ignore list on the stored node number.

## Limits and known failure modes

- **Misclassification**: a Meshtastic unicast between two other nodes that happens to parse as MeshCore can be sniffed or relayed. Broadcasts and frames to or from this node are excluded by the Meshtastic veto and the trial decrypt.
- **Hybrid sync loss**: the register value is measured, not characterised. Sensitivity and packet loss versus a normal build are unknown.
- **SX126x, LR11x0 and LR2021 only**: SX127x and SX128x cannot hear MeshCore with this firmware. The LR families alternate both sync words during the preamble when the profile allows it, and fall back to a static hybrid word otherwise.
- **Regions are up to you**: scoped floods follow the regions configured with `/mc REGION`; with none configured they are not relayed. A definition (`REGION DEF`, or the one baked into a build) stops at the first entry that does not fit (32 regions, names of up to 30 bytes) and says so, in the reply or in the boot log.
- **No screens in the app**: relay mode, ADVERT period, flood limits, regions and the firewall are set with `/mc` commands and kept by `SAVE`. The official Meshtastic app has no form for them.
- **Wall-clock time required**: group text, direct messages and ADVERTs are postponed until a valid time is available.
- **A clock set back**: MeshCore uses Meshtastic's clock as it is. When a better time source corrects a clock that ran ahead, MeshCore nodes ignore our ADVERTs (and repeater logins) as replays for as long as the clock had been ahead, then take them again. ZephCore slews its clock instead; that was left out on purpose so both protocols share one clock.
- **Filesystem required for continuity**: without `FSCom`, the identity is regenerated at boot and contacts are not persisted.
- **XEdDSA required for DMs**: excluding it disables key exchange, so direct messages cannot be sent or received.
- **Flash wear**: the identity is written once; contacts are rate-limited to one write per 10 minutes.

## Tests and debugging

Native tests:

- `test/test_meshcore_repeater` covers parsing and the Meshtastic veto, deduplication and path independence, flood bounds, queue ordering and eviction, the forward delay and contention estimate, wrap safety, stale drops, direct/TRACE/MULTIPART/CONTROL handling, path rewriting, ADVERT signing and verification, and role mapping.
- `test/test_meshcore_companion` covers channel hashes and interoperability vectors, group text round trips, MAC and tamper rejection, UTF-8 truncation, key normalisation, ECDH symmetry, direct text and ACK hashes, path returns, route learning and RouteHold, direct-message attempts, ACK replies, contact LRU and persistence, and node numbering.
- `test/test_meshcore_channel_access` and `test/test_meshcore_relay_guards` cover the slot draw, the global hold, `cad.ceiling`, the LBT counters, the twin guard and the MAC failure throttle.
- `test/test_meshcore_cad` covers the noise floor estimator, the adaptive CAD controller, the base `detPeak` tables and the probe scheduler.
- `test/test_meshcore_route_hold` covers RouteHold, TextRepeats and the direct-message retry policy.

Run them with the rest of the suite:

```bash
./bin/run-tests.sh
```

Diagnostic environment:

- `thinknode_m1_meshcore_rxtest` receives on MeshCore's own sync word (`0x1424`), isolating the hybrid value from a radio or parameter problem.

Useful log lines: `MeshCore frame:` (classification), `MeshCore relay queued:` (delay and priority), `MeshCore TX own/relay` (raw transmission), `MeshCore identity ready` and `MeshCore ADVERT queued`.

## Code map

| File                                                                                                | Responsibility                                                                            |
| --------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------- |
| `src/configuration.h`                                                                               | Feature flags and defaults.                                                               |
| `src/mesh/SX126xInterface.cpp`                                                                      | Hybrid sync word on RX, per-protocol sync word and preamble on TX.                        |
| `src/mesh/RadioLibInterface.cpp`                                                                    | RX interception, raw TX, relay and advert threads, identity and contact persistence.      |
| `src/mesh/MeshCoreRepeater.h/.cpp`                                                                  | Frame parser, dedupe policy, relay queue and delays, identity, ADVERT, discovery replies. |
| `src/mesh/MeshCoreChannelAccess.h/.cpp`, `MeshCoreLbtBackoff.h`, `MeshCoreContentionTracker.h/.cpp` | Global hold, slot draw, `cad.ceiling`, LBT counters, contention estimate.                 |
| `src/mesh/MeshCoreTwinGuard.h/.cpp`, `MeshCoreMacFailThrottle.h`                                    | Damaged-copy guard; MAC failure budget per source hash.                                   |
| `src/mesh/MeshCoreCad*.h/.cpp`, `MeshCoreAdaptiveCad.h/.cpp`, `MeshCoreNoiseFloorEstimator.h`       | Adaptive CAD of the MeshCore LBT scan.                                                    |
| `src/mesh/MeshCoreRouteHold.h`, `MeshCoreDmRetry.h`                                                 | Companion route memory and direct-message attempts.                                       |
| `src/mesh/MeshCoreDedup.h`                                                                          | Fixed ring of seen frame hashes.                                                          |
| `src/mesh/MeshCoreCompanion.h/.cpp`                                                                 | Group and direct text codecs, contacts, ACKs, injection into the Meshtastic router.       |
| `src/mesh/MeshCoreContacts.h`                                                                       | LRU contact table and node numbering.                                                     |
| `src/mesh/Channels.cpp`                                                                             | `MC:` channel detection, key normalisation and default seeding.                           |
| `src/mesh/MeshService.cpp`                                                                          | Intercepts outbound text and routes it to the MeshCore bridge.                            |
| `src/mesh/Router.cpp`                                                                               | `decodesOnOurChannels()`, the Meshtastic-first trial decrypt.                             |

## ZephCore base

The relay and companion follow ZephCore **1.19.0** (commit `0076c921`, 2026-12-07), which includes 1.18.3. Before this port they followed 1.18.2.

Ported:

| Area           | What                                                                                                                                                                                                                                                                                            |
| -------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Channel access | Slot draw from the end of the reception, global hold, final RX gate, CAD error retried in place, `cad.ceiling`, LBT counters, contention decay of at least one step.                                                                                                                            |
| Relay          | Twin guard, flooded ACK and PATH ahead of other floods, TRACE visit cap and whole hash entry, path returns only with a RESPONSE, ACK or filler extra, MAC failure budget per source hash, small-order keys refused.                                                                             |
| Adaptive CAD   | `CadController` and `NoiseFloorEstimator` with the 1.18.3 fixes (preamble-only probes, re-read after a 6 dB drop, thermal floor), for the MeshCore scan only.                                                                                                                                   |
| Companion      | Route learning and direct sends, 24-airtime flood wait, RouteHold, flooded ACK on a repeated text, path re-sent when a contact keeps flooding, 6-byte ACK. Attempts follow the MeshCore app, which the Meshtastic app does not replace.                                                         |
| SX126x         | The 0x8B5 sensitivity patch applied again after `reconfigure()`, since a warm sleep loses it.                                                                                                                                                                                                   |
| LR11x0, LR20x0 | A failed CAD never transmits. On LR11x0 the RX after a MeshCore CAD is started by command.                                                                                                                                                                                                      |
| LR2021         | Semtech's PA tables between 500 and 1000 MHz (-9..22 dBm) and on 2.4 GHz (-19..12 dBm); boards with `LR2021_CUSTOM_PA_TABLE` keep theirs, and below 500 MHz RadioLib's table stays. Crystal drift compensation (`SetTempCompCfg` relative) on boards without a TCXO, applied after every reset. |

Not ported, and why:

| ZephCore piece                                                    | Reason                                                                                                 |
| ----------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------ |
| RX duty cycle and DIO in sleep on SX126x and LR11xx               | This firmware listens continuously.                                                                    |
| Bandwidth validation per radio                                    | `/mtc LORA` takes a fixed set and RadioLib refuses the rest.                                           |
| Clearing `HF_XOSC_START_ERR` on LR11x0, SNR in quarter dB         | RadioLib already does both.                                                                            |
| Band-aware SX126x RSSI and AGC calibration below 600 MHz          | Not ported yet: the radio keeps RadioLib's calibration.                                                |
| Duty-cycle budget refill, airtime factor range, `tempradio`       | MeshCore uses Meshtastic's duty cycle (`airTime`) here; there is no airtime factor or temporary radio. |
| Two-radio forwarder, OTA, boards, multi-client companion, e-paper | Not part of this firmware.                                                                             |
| Clock slew (ADR 0013)                                             | MeshCore and Meshtastic share Meshtastic's clock, which steps both ways; see _Limits_.                 |

## Credits

The MeshCore protocol and its frame, crypto and ADVERT formats come from [MeshCore](https://github.com/meshcore-dev/MeshCore). The relay's contention tracking, slot draw, channel access, twin guard, adaptive CAD, queue ordering and the companion's route memory follow the design of [ZephCore](https://github.com/liquidraver/ZephCore) 1.19.0, the MeshCore Zephyr port. The base firmware, radio abstraction and client protocol come from [Meshtastic firmware](https://github.com/meshtastic/firmware).
