# Actualizar Meshtacore a Meshtastic 2.8.3 y Jentastic 2.8.301, con una estrategia de sync reutilizable

## Contexto

Han salido versiones nuevas de las dos bases del fork:

| Base | Última integrada aquí | Nueva | Relación con nuestra historia |
| --- | --- | --- | --- |
| Meshtastic oficial | 2.8.2 (`d5f1619`, ancestro real de `main`) | **2.8.3** (`65961e2`, 2026-11-30, 172 commits) | Se puede hacer merge |
| Jentastic (derpyspike) | 2.8.105 (merge), 2.8.201 (analizada, no se trajo nada) | **2.8.202** (2026-11-18) y **2.8.301** (2026-12-04, ya sobre 2.8.3) | Reescribe la historia en cada release (squash + rebase): **no se puede hacer merge** |

Lo que hay que tener en cuenta:

- Nuestro fork cambia 173 ficheros de upstream respecto a 2.8.2.
- 2.8.3 toca 652 ficheros. **92 coinciden** con los nuestros: radio (`RadioLibInterface`, `SX126x`, `LR11x0`, `LR20x0`), `Router`, `NodeDB`, `PhoneAPI`, `CryptoEngine`, `mesh.pb.h`, `AdminModule`…
- 2.8.3 trae además cambios de fondo: **C++20 en todo el proyecto**, driver SX126x compilado una sola vez, LR2021 con DC-DC y regulador desde STBY_RC, "stop sliding tx_after", se quitan los hooks `alterReceived`, y CLIENT_BASE rellena/adelanta favoritos.

Objetivo: traer todo lo nuevo y dejar documentada una estrategia para que las siguientes actualizaciones sean lo más fáciles posible.

## Estrategia (decidida)

**Dos vías, porque las dos bases se comportan distinto con git.**

### Vía A — Meshtastic oficial: merge real con runbook (como el ADR 0031 de ZephtaCore)

- **Una rama por release**: `sync/mt-X.Y.Z` desde `main`, con `git merge` del tag oficial (traído como `upstream-vX.Y.Z`).
  - `rerere` activado.
  - Nunca `-s ours` ni equivalentes.
  - Una release cada vez, sin apilar varias.
- **Resolver por capas.** En cada conflicto se vuelve a justificar el cambio del fork: si upstream ya lo resuelve, nos quedamos con lo de upstream y quitamos el nuestro.
- **Auditoría línea a línea** con `scripts/sync_audit.py`, adaptado del de ZephtaCore (MIT, del propio usuario).
  - Compara base vieja → fork viejo con base nueva → fork nuevo.
  - Avisa de líneas del fork o de upstream que se pierden dentro de ficheros que siguen existiendo.
  - Cambio necesario para este repo: detectar los tests de Unity (`RUN_TEST(name)`) en lugar de `tests/catalog.json`.
  - Cada sync tiene su fichero de excepciones con motivo: `docs/upstream/sync-audit-allow.txt`.
- **Costuras.** Toda edición nuestra en un fichero de upstream se marca con `// MESHTACORE:`, que ya se usa 9 veces. No uso `MTC:` porque ya se usa para comentarios de `/mtc`.
  - El código propio sigue en ficheros propios (`*MeshCore*`, `NexusMeshtacore*`), como ya dice la memoria del flujo de sync.
  - Inventario vivo de costuras en el runbook. La tendencia debe ser tener cada vez menos.

### Vía B — Jentastic: port selectivo con registro

- No se hace merge: su `git merge` volvería a traer todo Nexus como si fuera nuevo y chocaría con nuestra copia de Nexus.
- **Registro** `docs/upstream/jentastic-ledger.md`: una fila por commit de Jentastic con fecha, asunto, patch-id, decisión (traído / descartado / pendiente) y motivo.
  - Los hashes cambian al rebasar, así que la clave es el asunto más el patch-id.
- **Script** `scripts/jentastic_new_commits.py`: lista los commits de un tag de Jentastic que no están en el oficial en que se basa, ni en el registro, ni en nuestra rama (por patch-id). Así cada release nueva se revisa en minutos.
- Orden: **primero la vía A** (Meshtastic 2.8.3) y **después la B**, porque Jentastic 2.8.301 ya está sobre 2.8.3 y sus cambios aplican mejor sobre la misma base.

### Documentación

`docs/upstream/UPSTREAM_SYNC.md` contendrá:

- las tres capas (oficial, Nexus de Jentastic, nuestra);
- el procedimiento paso a paso de cada vía;
- la puerta de verificación;
- las trampas conocidas, sacadas de la memoria y ampliadas:
  - campos 63/64 de `mesh.pb.h` parcheados a mano;
  - el vault de Nexus con versiones renumeradas;
  - `applyReceiveConfig()` en cada re-armado;
  - `CRYPTO_AES_NO_DECRYPT` en el `nrf52.ini` de Jentastic;
  - `trunk fmt` excluido en ficheros de upstream;
  - el pin de pio 6.2.0;
- el inventario de costuras.

Una vez escrito, `.github/copilot-instructions.md` / `CLAUDE.md` lo enlazarán.

**Versión**: se mantiene la convención actual (base 2.8.2 → `2.8.201`), así que con base 2.8.3 pasa a `2.8.301`.

## Fases

### Fase 0 — Cerrar la PR de ZephCore (ya en curso)

1. Completar en `docs/zephcore-1.19-port.md` la tabla de builds con cutretech (65,0 %) y meshnology_w12 (36,5 %): las 8 placas compilan sin errores. Commit.
2. Push de `xejarque/update-zephcore-core` y `gh pr create` con el texto ya preparado (`scratchpad/pr-body.md`).
3. Lanzar `/code-review high` sobre la PR.
4. Banco en la GAT562 y merge a `main` **solo con tu OK**.

### Fase 1 — Herramientas y runbook (rama `docs/upstream-sync`, desde `main`)

- `docs/upstream/UPSTREAM_SYNC.md`, `docs/upstream/jentastic-ledger.md`, `docs/upstream/sync-audit-allow.txt` (vacío).
- `scripts/sync_audit.py`, adaptado.
- `scripts/jentastic_new_commits.py`.
- Rellenar el registro con los 80 commits de Jentastic desde 2.8.103:
  - las decisiones ya tomadas (2.8.105 traído, 2.8.201 descartado);
  - las de esta sesión.
- Probar el script de auditoría contra el merge de 2.8.2, que ya conocemos: debe reportar cero cosas o solo excepciones justificadas.

### Fase 2 — Merge de Meshtastic 2.8.3 (rama `sync/mt-2.8.3`, desde `main` con ZephCore ya dentro)

1. Línea base: tests nativos completos (`./bin/run-tests.sh`) y la lista de fallos que ya existían.
2. `git fetch https://github.com/meshtastic/firmware refs/tags/v2.8.3.65961e2:refs/tags/upstream-v2.8.3`, y después `git merge upstream-v2.8.3`.
3. Resolver por capas:
   - **Radio**:
     - `RadioLibInterface` (tx_after, CAD→RX, nuestros ganchos MeshCore y el CAD adaptativo);
     - `SX126xInterface` (driver único frente a nuestro 0x8B5 y el sync híbrido);
     - `LR20x0Interface` (regulador DC-DC frente a nuestro `SetTempCompCfg` y las tablas PA de Semtech);
     - `LR11x0` (recuperación del bootloader).
   - **Router / NodeDB / PhoneAPI**: CLIENT_BASE, el slot LoRa que se persiste, la WebSocket API.
   - **Protobufs**: `mesh.pb.h` con nuestros tags 63/64 sobre los nuevos de upstream.
   - **Build**: C++20 (compilar nuestro código y arreglar avisos o errores), `platformio.ini`, `nrf52.ini`, `version.properties` → 2.8.301.
   - **Módulos**: comprobar si algo nuestro usaba `alterReceived` (hoy solo aparece en ficheros de upstream).
4. `sync_audit.py` limpio.
5. Puerta de verificación (abajo).
6. PR.

### Fase 3 — Port de Jentastic 2.8.202 / 2.8.301 (una PR por bloque, en este orden)

| # | Bloque | Origen (JT) | Notas |
| --- | --- | --- | --- |
| 3a | Arreglos `/nexus` | `30f98532e` (lo que es de Nexus), `68ffc0c90` | Siempre contesta, respuestas pisadas, datos mal guardados, RSSI/RT/SR callan ante comandos del propio nodo. Se portan a mano sobre nuestro `NexusCommands.cpp`, que ha divergido |
| 3b | LR2021: error de frecuencia | `f16388349` | Con su test en `test_radio` |
| 3c | CLIENT_BASE `BASEFILL` / `BASEEARLY` | `30f98532e` | Depende de 2.8.3 (fase 2) |
| 3d | Variantes | `cutretech-esp32s3-e80-lr2021`, `seeed-xiao-s3-nicerf-lr2021`, `nrf52_promicro_diy_nicerf_lr2021` + `bin/apply_radiolib_dio7_paen.py` | Build de cada una |
| 3e | Oxi Backup (nRF52840) | `OxiBackup*`, linker, `test_oxi_backup` | Cambia el linker (página en `0xEC000`, warm node store desactivado): contrastar con nuestro layout de flash y la rama QSPI |
| 3f | Flash externa (L1/X1/Xiao) | `ExternalFlash`, `NexusExtStorage`, `NexusExtLayout` | **Unificar** con nuestra `feat/qspi-external-storage`: una sola capa de almacenamiento, no dos |
| 3g | LR2021 `CONVOLUTIONAL` | `93ee8a325` | Comprobar antes que un receptor sin la opción sigue decodificando |
| 3h | Multi-SF / TIER / SPLIT | `NexusMultiSF.h`, `NexusTxHook*`, `NexusSf*`, `rx_sf_tier` (tag 68), vault por SF (v77), CHUTIL y TEXTSF por SF | Encaja con nuestros ganchos MeshCore en `RadioLibInterface` |
| 3i | RNode + microreticulum | `RNode*`, `MicroReticulumEngine*` | Adaptar sus enganches de JenCore (JC flags, raw tunnel) a nuestro MeshCore |
| 3j | JenWAN / JenTag | `JenWAN*`, `JenTag.h` | Grandes y opcionales |

Reglas comunes a todos los bloques:

- **Activación**: como en Jentastic, cada función entra con su flag a 0 en `configuration.h` y se activa por variante. En Jentastic:
  - JenCore está activo en Heltec V3/V4, T-Deck y promicro SX1262;
  - RNode y microreticulum en ESP32-S3 (cutretech, Heltec V4, Xiao NiceRF…);
  - JenWAN en cutretech, X1 y T1000-E;
  - la flash externa en X1, L1 y Xiao nRF52840.

  En nRF52 solo se activa si cabe, midiendo flash y RAM en cada placa.
- **Vault**: las versiones de Jentastic (hasta v77; se salta v76) se renumeran por encima de las nuestras en `nexus::decodeVault`, sin perder la configuración actual. Cada lectura de una versión antigua tiene su test.
- **Código adaptado**: cabecera de licencia y `LICENSES/README.md`. Fila en el registro.

### Fase 4 — JenCore frente a nuestro MeshCore (primero análisis)

1. Documento `docs/upstream/jencore-vs-meshcore.md` con la comparación función por función:
   - relé, companion, contactos, vault, comandos, tests;
   - fidelidad a MeshCore/ZephCore;
   - RAM y flash.
2. Recomendación: portar lo que valga de JenCore a nuestros `MeshCore*`, o tener las dos implementaciones.
3. Si se quieren las dos, **se elige con un ajuste en tiempo de ejecución**. Las dos tienen que estar compiladas, así que solo es viable donde haya flash (ESP32). Requiere:
   - arbitrar la radio y el sync word;
   - que solo una esté activa a la vez;
   - una prueba A/B en el banco.

   La implementación se decide después del documento.

### Fuera de este plan (tarea futura aparte)

- **Política de canal de `/nexus`**: no te preocupa el alias `/mtc nexus`, pero sí ocupar uno de los 8 canales solo para administración. Se refinará en una tarea dedicada; en la fase 3a no se porta la restricción de canal.

## Verificación (puerta de cada fase)

1. Tests nativos completos (`./bin/run-tests.sh`, exit 0 o los mismos fallos de la línea base) y las suites nuevas de cada bloque (`test_oxi_backup`, `test_multi_sf`, `test_nexus_sf_*`, `test_jenwan`…).
2. `scripts/sync_audit.py` sin avisos fuera del fichero de excepciones (fase 2).
3. Builds limpios (`rm -rf .pio/build/<env>`):
   - GAT562, ThinkNode M1 (flash ≤ ~95 %), T1000-E, RAK3401 LR2021, promicro_diy_tcxo, Heltec V3, cutretech LR2021, meshnology_w12;
   - una placa de control sin MeshCore;
   - las variantes nuevas.
4. Banco GAT562 (y M1 cuando toque nRF52/BLE):
   - tráfico mixto MT/MC, `/mtcl RAM` y `/mtcl FS` antes y después;
   - BLE con la app;
   - restaurar Oxi Backup en una copia desechable.
5. Nada a `main` sin prueba en placa y tu confirmación.

## Ficheros clave

- Nuevos:
  - `docs/upstream/UPSTREAM_SYNC.md`, `docs/upstream/jentastic-ledger.md`, `docs/upstream/sync-audit-allow.txt`, `docs/upstream/jencore-vs-meshcore.md`;
  - `scripts/sync_audit.py` (desde `~/git/ZephtaCore/zephcore/scripts/sync_audit.py`), `scripts/jentastic_new_commits.py`.
- Merge: `src/mesh/RadioLibInterface.{h,cpp}`, `SX126xInterface.*`, `LR20x0Interface.*`, `src/mesh/generated/meshtastic/mesh.pb.h`, `Router.cpp`, `NodeDB.cpp`, `platformio.ini`, `version.properties`.
- Port: `src/modules/NexusCommands.cpp`, `NexusModule.*`, `NexusRuntime.h` (`decodeVault`), `src/configuration.h`, variantes.

## Memoria (tras aprobar)

- Actualizar `jentastic-merge-decisions`: ahora sí se traen RNode/microreticulum, multi-SF/TIER/SPLIT, rx_sf_tier, el vault por SF, JenWAN/JenTag, Oxi Backup y la flash externa, con flags por placa. JenCore queda pendiente del análisis.
- Nueva memoria con la estrategia de dos vías y dónde vive el runbook.
