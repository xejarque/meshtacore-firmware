# Registro de commits de Jentastic

Una fila por commit de Jentastic que no viene de Meshtastic oficial. Jentastic reescribe su historia en cada
release, así que la clave es el patch-id, o la fecha y el asunto, no el hash. Procedimiento:
[UPSTREAM_SYNC.md](UPSTREAM_SYNC.md).

Decisiones: `traído`, `en parte`, `descartado`, `pendiente`. Los bloques y fases son los del
[plan](PLAN-mt-2.8.3-jt-2.8.301.md).

Revisado hasta: **v2.8.301**.

| Fecha | Patch-id | Asunto | Decisión | Motivo |
| --- | --- | --- | --- | --- |
| 2026-10-12 | `fc37eac87ad3` | Jentastic-Nexus 2.8.103 squashed commit. (which is the Nexus-2.7.269 rebased onto the upstream firmware 2.8.1 | traído | base del fork (2.8.103) |
| 2026-10-12 | `59bf417fd411` | CI: add ungated Nexus Draft Release workflow (workflow_dispatch | pendiente | sin revisar |
| 2026-10-12 | `5237745706e0` | CI: A few changes to the Nexus CI to see if it works now | pendiente | sin revisar |
| 2026-10-12 | `18ad832e4ab0` | CI: another attempt at fixing it | pendiente | sin revisar |
| 2026-10-13 | `16d893c56864` | CI: more fixes to try to prevent the PlatformIO Fortran error | pendiente | sin revisar |
| 2026-10-13 | `242300d5c79d` | CI: fix the broken Action yet again. | pendiente | sin revisar |
| 2026-10-16 | `dfe1af4eaca4` | CI: Another fix | traído | merge 09515ffb9 |
| 2026-10-16 | `3b0a203f57f8` | refactor: General code cleanup. And removal of old dead code. | traído | merge 09515ffb9 |
| 2026-10-16 | `8afb2c6eb7c9` | feature: Early support for FSK/GFSK and FLRC on compatible chips. | traído | merge 09515ffb9 |
| 2026-10-16 | `d82388ffad28` | Quick weight reduction on all NRF52 variants, removing Telemetry and Environment DBs. | descartado | cubierto por Meshtastic 2.8.2 (2026-11-06) |
| 2026-10-16 | `bff86cf53629` | Version bump | traído | merge 09515ffb9 |
| 2026-10-16 | `6bde44b7623d` | CI: add Promicro SX1262-noscreen and 2 community boards to the release matrix for the release build. | traído | merge 09515ffb9 |
| 2026-10-16 | `3a11a2b1ba2b` | CI: another attempt at fixing the PlatformIO Fortran error on ESP32s | traído | merge 09515ffb9 |
| 2026-10-18 | `fb7e9383d65e` | docs: Add vibe-redacted explanation for SETFSK/SETFLRC (pending review) | traído | merge 09515ffb9 |
| 2026-10-18 | `237a77ede02e` | feat: Make the Nexus LORA-STATUS (LRS) command aware of the two alternate modems (FSK and FLRC). | traído | merge 09515ffb9 |
| 2026-10-18 | `957558b8643d` | fix: various attempts at making FSK work properly, now at least it seems to configure and transmit. | traído | merge 09515ffb9 |
| 2026-10-19 | `8b608a8be2f6` | CI: more changes for the PlatformIO pin for the Fortran error. | traído | merge 09515ffb9 |
| 2026-10-19 | `8ff90caa9c1a` | fix: More FSK related fixes. | traído | merge 09515ffb9 |
| 2026-10-19 | `5fb4c8c6f762` | fix: /nexus-local fix. | traído | merge 09515ffb9 |
| 2026-10-21 | `cc85081f6c35` | refactor: Refactored the old /nexus preset command, now fully prepared for 2.8+ | traído | merge 09515ffb9 |
| 2026-10-21 | `5a23ebd0223f` | CI: more CI changes | traído | merge 09515ffb9 |
| 2026-10-21 | `ad1306d45c83` | fix: Pin changes on the cutretech-s3 variant. | traído | merge 09515ffb9 |
| 2026-10-22 | `c04e6af6d581` | docs: Updated README | traído | merge 09515ffb9 |
| 2026-10-24 | `c2271366e671` | features: Squashed commit with a few features, JenCore, JenRNode, hybrid syncwords, multi frequency setups, etc. | en parte | merge selectivo 9d42a82b8; lo de JenCore, RNode, multi-SF y SPLIT vuelve a estar pendiente (bloques 3h, 3i y fase 4) |
| 2026-10-24 | `64a475d40c9e` | Add missing copyright and license headers. | en parte | merge selectivo 9d42a82b8; lo de JenCore, RNode, multi-SF y SPLIT vuelve a estar pendiente (bloques 3h, 3i y fase 4) |
| 2026-10-25 | `30091a8537ab` | fix: More fixes from Pablo's bench test for the SX1280, plus optional packet profiler | descartado | solo FSK/FLRC, no se usan; el sync word nuevo rompe compatibilidad (2026-11-06) |
| 2026-10-27 | `39cefb0b1f60` | Squashed commit with fixes to the Split system added JenCore and JenRNode to the LR2021 multi tier system, and other similar fixes. | en parte | merge selectivo 9d42a82b8; lo de JenCore, RNode, multi-SF y SPLIT vuelve a estar pendiente (bloques 3h, 3i y fase 4) |
| 2026-10-27 | `178c8939789b` | feat: Configurable advert timings. | en parte | merge selectivo 9d42a82b8; lo de JenCore, RNode, multi-SF y SPLIT vuelve a estar pendiente (bloques 3h, 3i y fase 4) |
| 2026-10-29 | `12b9fe7a34b0` | Mutliple improvements to the MultiSF/JC/JRNode radio system. As well as general code cleanup and fixes (Squashed commit) | en parte | merge selectivo 9d42a82b8; lo de JenCore, RNode, multi-SF y SPLIT vuelve a estar pendiente (bloques 3h, 3i y fase 4) |
| 2026-10-29 | `5e66643de887` | Version bump | en parte | merge selectivo 9d42a82b8; lo de JenCore, RNode, multi-SF y SPLIT vuelve a estar pendiente (bloques 3h, 3i y fase 4) |
| 2026-10-31 | `5da821669259` | General variant fixes, plus various improvements for custom apps. (Squashed commit) | en parte | merge selectivo 9d42a82b8; lo de JenCore, RNode, multi-SF y SPLIT vuelve a estar pendiente (bloques 3h, 3i y fase 4) |
| 2026-11-01 | `b8b36862f441` | Few variant changes, plus docs updated with the SPLIT system, TIER system, and the JenCore and JenRNode. | en parte | merge selectivo 9d42a82b8; lo de JenCore, RNode, multi-SF y SPLIT vuelve a estar pendiente (bloques 3h, 3i y fase 4) |
| 2026-11-02 | `f8deab766cc5` | feat: Full DerpyCore suit of features added to JenCore | pendiente | fase 4: JenCore frente a nuestro MeshCore |
| 2026-11-02 | `ebba6551a099` | fix(build): fit JenCore path in FromRadio budget and add DMShell radio include | pendiente | fase 4: JenCore frente a nuestro MeshCore |
| 2026-11-03 | `7cd631607a69` | fix: Few fixes from the rebase to 2.8.2 | pendiente | sin revisar |
| 2026-11-03 | `9534ca9edc3e` | fix(nexus): sync 2.8.2 radio fixes from Nexus-28200 | pendiente | sin revisar |
| 2026-11-03 | `cb760b245e05` | fix(radio): restore RX config on readout task re-arm | pendiente | sin revisar |
| 2026-11-03 | `c88c353da86c` | fix(radio): deliver readout frames on every notification | pendiente | sin revisar |
| 2026-11-03 | `99f84accc73d` | JenCore DISCOVER and STATUS fixes. | pendiente | fase 4: JenCore frente a nuestro MeshCore |
| 2026-11-04 | `2cc9ef56f9e8` | More variants weight reduction. | en parte | flags NEXUS_EXCLUDE_UI_* en 87c4f3b56 |
| 2026-11-04 | `ddbe254dec0d` | Few changes on the build-nexus targets | pendiente | sin revisar |
| 2026-11-04 | `7f0bc83d93e6` | feat: Add TIER Cat for Catalonia. Plus switched the TX for Meshtastic on TIER Madrid to SF7 to make it more user friendly. | pendiente | bloque 3h: multi-SF / TIER / SPLIT |
| 2026-11-04 | `792ab79eb4e4` | test(multi-sf): pin Catalonia preset and Madrid SF7 TX | pendiente | bloque 3h: multi-SF / TIER / SPLIT |
| 2026-11-04 | `38b16f8db9f1` | Version bump to 2.8.201 | pendiente | sin revisar |
| 2026-11-03 | `6be72f5fb018` | ci(nexus): build ESP targets with PlatformIO 6.2.0 | pendiente | sin revisar |
| 2026-11-04 | `0a1502805ea2` | ci(nexus): add hybrid-only release bundle | pendiente | sin revisar |
| 2026-11-04 | `f21ae926b298` | fix(build): keep release dir and pin ESP32 appstate to 6.2.0 | pendiente | sin revisar |
| 2026-11-05 | `a170d1af05d9` | fix: JRNode packet drop bug fix. | pendiente | bloque 3i: RNode y microreticulum |
| 2026-11-05 | `ab2e1be37787` | fix: Several JC improvements to the trace/ping handling. | pendiente | fase 4: JenCore frente a nuestro MeshCore |
| 2026-11-05 | `c10a08aad30c` | Updated the reference wifiotas.sh script to be able to handle stuck WifiOTAs with a helper OTA python script. | pendiente | sin revisar |
| 2026-11-05 | `e4cc718fb086` | Various variant improvements for @lazynoda's web builder. | descartado | variantes del builder con JenCore/RNode (2026-11-06) |
| 2026-11-05 | `cdca71a7abd7` | docs: Add Software BOM. | pendiente | sin revisar |
| 2026-11-05 | `3de305c3e13a` | Improved /nexus RSSI and PPING logic when used from JC. | pendiente | fase 4: JenCore frente a nuestro MeshCore |
| 2026-11-05 | `45d71346edd0` | Updated the README upstream version badge. | pendiente | sin revisar |
| 2026-11-06 | `0b9f3ad31ed6` | Jentag implementation. | pendiente | bloque 3j: JenWAN / JenTag |
| 2026-11-06 | `14413ae97a5d` | Added tests | pendiente | bloque 3j: JenWAN / JenTag |
| 2026-11-06 | `d0333c6b39ff` | Initial microreticulum implementation. | pendiente | bloque 3i: RNode y microreticulum |
| 2026-11-07 | `9fd3817fd809` | More microreticulum integration improvements. | pendiente | bloque 3i: RNode y microreticulum |
| 2026-11-07 | `ee5703090b6e` | Initial LoRaWAN implementation. | pendiente | bloque 3j: JenWAN / JenTag |
| 2026-11-07 | `29305d5a0eae` | fix: 11 correctness fixes in the JenTag / RNode micro-mode path | pendiente | bloque 3j: JenWAN / JenTag |
| 2026-11-07 | `3a831b4893e9` | Add JenWAN native tests. | pendiente | bloque 3j: JenWAN / JenTag |
| 2026-11-07 | `b318c8809cb1` | fix: 3 high-severity defects in the JenWAN LoRaWAN path | pendiente | bloque 3j: JenWAN / JenTag |
| 2026-11-07 | `90f18db8a074` | fix: remaining JenWAN review findings (3, 4, 6-11) | pendiente | bloque 3j: JenWAN / JenTag |
| 2026-11-08 | `25c646816bfb` | fix(jenwan): close the whitespace bypass in the key-command guard | pendiente | bloque 3j: JenWAN / JenTag |
| 2026-11-08 | `06146a93ea3c` | fix(jenwan): stop re-deriving the key-command whitespace set | pendiente | bloque 3j: JenWAN / JenTag |
| 2026-11-08 | `bc8a3e665084` | feat: JC-aware RSSI/PPING flags and raw MeshCore/RNode tunnel | pendiente | bloque 3i: RNode y microreticulum |
| 2026-11-08 | `bb7ca107c1fc` | Bump version | pendiente | sin revisar |
| 2026-11-08 | `5005efb14ced` | feat: add Javi LR2021 (NiceRF LoRa2021F33-2G4) DIY variant | pendiente | bloque 3d: variantes |
| 2026-11-08 | `946ea75275e7` | build(javi-lr2021): apply the DIO7 PA-enable patch automatically | pendiente | bloque 3d: variantes |
| 2026-11-09 | `69f20df0edf7` | fix(tier): parse MAIN and SIDE tokens as NUL-terminated tokens | pendiente | bloque 3h: multi-SF / TIER / SPLIT |
| 2026-11-09 | `223648eb368b` | fix: LR2021 TIER/multi-SF side detectors going deaf after the first TX | pendiente | bloque 3h: multi-SF / TIER / SPLIT |
| 2026-11-09 | `8f21419fa05c` | fix: JenWAN related Vault crash. | pendiente | bloque 3j: JenWAN / JenTag |
| 2026-11-10 | `9651eda2da18` | feat: MVP External Flash use, in the Seeed L1 and X1. | pendiente | bloque 3f: flash externa |
| 2026-11-12 | `af4f1f2d3031` | few variant changes for the external flash storage, as well as TIER presets. | pendiente | bloque 3f: flash externa |
| 2026-11-14 | `4fbbc834f723` | DIY Variant, and reorganized license files. | pendiente | bloque 3d: variantes |
| 2026-12-01 | `32c73d100a85` | Nexus 2.8.301 | pendiente | bloques 3a y 3c: arreglos /nexus y CLIENT_BASE |
| 2026-12-01 | `ea324c072a11` | Nexus 2.8.301: CI build fixes, LR2021 frequency error | pendiente | bloque 3b: error de frecuencia en LR2021 |
| 2026-12-02 | `73ae97a5b1a8` | Nexus 2.8.301: promicro PositionDB, OxiOTA ext flash partition | en parte | 3e Oxi Backup traído (sin restaurar vaults ajenos, comando en `NexusOxiBackupCommand.cpp`); 3f flash externa pendiente |
| 2026-12-03 | `483fb8abb912` | LR2021: /nexus CONVOLUTIONAL, TX with LI + convolutional coding | pendiente | bloque 3g: LR2021 CONVOLUTIONAL |
| 2026-12-04 | `5421b57ce69f` | /nexus RSSI, RT, SR: stay silent on the node's own commands | pendiente | bloque 3a: arreglos /nexus |
