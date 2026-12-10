# Licenses

The code in this repository is under the licenses below. Each file says which one applies.

| Code | License | Text | Marked by |
| --- | --- | --- | --- |
| Meshtastic firmware (inherited base) | GPL-3.0 | [`LICENSE-GPL`](../LICENSE-GPL) | no license tag at the top of the file |
| Nexus (Jentastic), Meshtacore additions, MeshCore relay and companion | AGPL-3.0-only | [`LICENSE`](../LICENSE) | `SPDX-License-Identifier: AGPL-3.0-only` at the top of the file |
| Code adapted from ZephCore 1.19.0 (contention tracker, channel access and slot draw, twin guard, MAC failure throttle, adaptive CAD, route memory, direct-message retries, LR2021 PA tables) | MIT | [`MIT-ZephCore.txt`](MIT-ZephCore.txt) | an `Adapted from ZephCore` line at the top of the file, under its AGPL tag: `src/mesh/MeshCoreRepeater.cpp`, `MeshCoreChannelAccess.*`, `MeshCoreLbtBackoff.h`, `MeshCoreContentionTracker.*`, `MeshCoreTwinGuard.*`, `MeshCoreMacFailThrottle.h`, `MeshCoreCad*`, `MeshCoreAdaptiveCad.*`, `MeshCoreNoiseFloorEstimator.h`, `MeshCoreRouteHold.h`, `MeshCoreDmRetry.h` and `LR2021SemtechPaTables.h` |

Third-party files in the tree:

| File | License | Notice |
| --- | --- | --- |
| `custom_builder_web/vendor/fflate.js` | MIT | [`fflate.LICENSE`](../custom_builder_web/vendor/fflate.LICENSE) |
| `custom_builder_web/vendor/qrcode.js` | MIT | [`qrcode.LICENSE`](../custom_builder_web/vendor/qrcode.LICENSE) |
| `custom_builder_web/vendor/esptool-js.bundle.js` | Apache-2.0 | [`esptool-js.LICENSE`](../custom_builder_web/vendor/esptool-js.LICENSE) |
| Fonts in `custom_builder_web/docs/diagramas/*.html` | SIL OFL 1.1 | notice included in those files |

[MeshCore](https://github.com/meshcore-dev/MeshCore) (MIT) is the protocol reference. No code is copied from it.
