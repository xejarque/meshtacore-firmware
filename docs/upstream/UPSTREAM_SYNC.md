# Cómo traer las actualizaciones de upstream

Meshtacore tiene tres capas:

| Capa | Origen | Cómo se actualiza |
| --- | --- | --- |
| Meshtastic oficial | `meshtastic/firmware`, tags `vX.Y.Z.<hash>` | **Merge real** (vía A) |
| Nexus (Jentastic) | `derpyspike/jentastic`, remoto `upstream` | **Port selectivo** con registro (vía B) |
| Meshtacore (nuestra) | ficheros `*MeshCore*`, `NexusMeshtacore*` y las costuras | Es lo que hay que conservar |

Las dos bases se tratan distinto porque Jentastic reescribe su historia en cada release (squash y rebase): un
`git merge` volvería a traer todo Nexus como si fuera nuevo.

Orden cuando salen las dos: primero la vía A y después la B, porque Jentastic se publica sobre la oficial.

## Reglas comunes

- Rama aparte desde `main`, en un worktree nuevo. Nunca directamente en `main`.
- Nada entra en `main` sin prueba en placa y confirmación del propietario. La PR va directa a `main` con merge commit.
- Nunca `git stash` a secas: la pila se comparte entre worktrees.
- El código nuevo va en ficheros propios. En los de upstream solo quedan ganchos.

## Vía A: Meshtastic oficial

Una rama por release, una release cada vez.

1. **Línea base.** En `main`, ejecuta todos los tests (`./bin/run-tests.sh`; en macOS `./bin/test-native-docker.sh`)
   y guarda la lista de los que ya fallan.
2. **Traer el tag** con un nombre local estable:

   ```bash
   git fetch --no-tags https://github.com/meshtastic/firmware refs/tags/vX.Y.Z.<hash>:refs/tags/upstream-vX.Y.Z
   ```

3. **Merge** en `sync/mt-X.Y.Z`, con `rerere` activado (`git config rerere.enabled true`):

   ```bash
   git merge upstream-vX.Y.Z
   ```

   Nunca `-s ours` ni equivalentes.
4. **Resolver por capas** (radio, router y NodeDB, protobufs, build, módulos). En cada conflicto hay que volver a
   justificar el cambio del fork: si upstream ya lo resuelve, se queda lo de upstream y se borra el nuestro. La
   costura que sobreviva se marca con `// MESHTACORE: <motivo>`.
5. **Auditar línea a línea.** Un merge sin conflictos también puede perder código:

   ```bash
   scripts/sync_audit.py \
     --old-base $(git merge-base origin/main upstream-vX.Y.Z) \
     --old-fork origin/main \
     --new-base upstream-vX.Y.Z
   ```

   La base antigua es el `merge-base`, no el tag anterior: `main` puede llevar commits oficiales posteriores a él.
   El resultado se audita con `--new-fork <ref>`; por defecto es `HEAD`.

   Cada línea reportada se recupera o se anota con su motivo en [sync-audit-allow.txt](sync-audit-allow.txt). El
   fichero vale para un solo sync: vacíalo al empezar el siguiente.

   Como referencia, el merge de 2.8.2 reporta 23 líneas del fork y 17 de upstream, todas adaptaciones
   deliberadas, y ningún test perdido:

   ```bash
   scripts/sync_audit.py --old-base 8e6a88d06 --old-fork 62f30859b^1 \
     --new-base 62f30859b^2 --new-fork 62f30859b --allow /dev/null
   ```

6. **Versión** en `version.properties`: base `2.8.3` → `2.8.301`.
7. **Puerta de verificación** (abajo) y PR.

## Vía B: Jentastic

1. Trae la release: `git fetch upstream --tags`.
2. Lista lo que nadie ha revisado:

   ```bash
   scripts/jentastic_new_commits.py vX.Y.Z --base upstream-v<oficial en que se basa>
   ```

3. Pega las filas en [jentastic-ledger.md](jentastic-ledger.md) y decide cada una: `traído`, `en parte`,
   `descartado` o `pendiente`, siempre con motivo. Actualiza la línea "Revisado hasta".
4. Porta **una PR por bloque**, a mano, sobre nuestro código.
   - Cada función entra con su flag a 0 en `configuration.h` y se activa por variante.
   - En nRF52 solo se activa si cabe: mide flash y RAM en cada placa.
   - Las versiones del vault de Jentastic se renumeran por encima de las nuestras en `nexus::decodeVault`, con un
     test por cada versión antigua que se lea.
   - El código adaptado lleva cabecera de licencia y se anota en `LICENSES/README.md`.

## Puerta de verificación

1. Todos los tests nativos: verde, o los mismos fallos que la línea base. Más las suites nuevas.
2. `scripts/sync_audit.py` sin avisos (vía A).
3. Builds limpios (`rm -rf .pio/build/<env>` antes de cada uno):
   - GAT562, ThinkNode M1 (flash ≤ ~95 %), T1000-E, RAK3401 LR2021, `nrf52_promicro_diy_tcxo`, Heltec V3,
     cutretech LR2021, meshnology_w12;
   - una placa sin MeshCore;
   - las variantes nuevas.
4. En placa: tráfico mezclado Meshtastic y MeshCore, `/mtcl RAM` y `/mtcl FS` antes y después, y BLE con la app.
5. Confirmación del propietario.

## Trampas conocidas

- **`mesh.pb.h`** tiene los campos 63 y 64 de Nexus añadidos a mano. Al regenerar protobufs se pierden.
- **Vault de Nexus**: `nexus::decodeVault` (`NexusRuntime.h`) tiene un `case` por versión con sus offsets. Nuestras
  versiones ya no coinciden con las de Jentastic. Si una versión nueva no encaja, el vault se rechaza y se pierde la
  configuración del usuario.
- **Re-armado de RX**: tras transmitir una trama MeshCore la recepción se re-arma sin pasar por `startReceive()`.
  Todo re-armado debe llamar a `applyReceiveConfig()` (sync word híbrido y preámbulo) en SX126x, LR11x0 y LR20x0, o
  el nodo queda sordo a Meshtastic.
- **`maybeSendMeshCoreFrame`**: con el canal ocupado se usa `rearmReceive()`, no `startReceive()`, que aborta la
  trama que el CAD acaba de detectar.
- **`ISR_RX`**: primero la rama de la tarea de lectura; el filtro de preámbulo solo va en la rama sin tarea.
- **`CRYPTO_AES_NO_DECRYPT`** (en el `nrf52.ini` de Jentastic) rompe el descifrado de MeshCore.
- **`RadioLibInterface.h`** no debe incluir `NexusModule.h`: crea un ciclo que rompe el build nativo.
- **`trunk fmt`**: los ficheros que upstream edita están excluidos en `.trunk/trunk.yaml`. Si formateas uno, sus
  líneas cambian y generan conflictos en cada sync. Añádelo a la lista antes de editarlo.
- **Toolchain**: `pioarduino` y `platformio` en `6.2.0` exacto (ver `CLAUDE.md`).
- **Canales `MC:`**: los que sembramos pueden colisionar con el hash de 8 bits que usan tests de upstream.

## Costuras

Ficheros de upstream donde más pesa nuestro código (líneas añadidas respecto a 2.8.2, sin `generated/`). El
objetivo es que cada sync las reduzca.

| Fichero | Líneas añadidas |
| --- | --- |
| `src/mesh/RadioLibInterface.h` | 434 |
| `src/mesh/LR20x0Interface.cpp` | 381 |
| `src/mesh/NodeDB.cpp` | 330 |
| `src/platform/nrf52/NRF52Bluetooth.cpp` | 323 |
| `src/platform/nrf52/main-nrf52.cpp` | 307 |
| `src/mesh/SX126xInterface.cpp` | 302 |
| `src/mesh/LR11x0Interface.cpp` | 253 |
| `src/mesh/RadioLibInterface.cpp` | 232 |
| `src/mesh/SX128xInterface.cpp` | 221 |
| `src/mesh/Router.cpp` | 184 |

En total el fork modifica 177 ficheros de upstream (109 en `src/`). Para recalcularlo:

```bash
git diff --numstat --diff-filter=M upstream-v<base> HEAD -- src | sort -rn
```
