# Plan de pruebas antes de cada release

Estado: propuesta (2026-12-28). Referencia de ZephtaCore: `fork/dev` 505b934b (1.19.1-ztc.4).

## 1. Situación actual

| Qué                                                 | Cuándo corre hoy                               |
| --------------------------------------------------- | ---------------------------------------------- |
| Suites nativas (`test/`)                            | En PR a `develop` o `main` marcada como lista  |
| Trunk y Semgrep                                     | En PR                                          |
| 193 pruebas web (`custom_builder_web/tests`)        | **Nunca en CI** (en local pasan las 193)       |
| 39 pruebas de scripts (`.github/scripts/test_*.py`) | **Nunca en CI** (en local pasan las 39)        |
| Compilación de placas                               | **No en la PR**; solo en el nocturno de `main` |
| MeshBench (`tests/meshbench`)                       | A mano, en local                               |
| Placa real                                          | A mano, sin lista fija                         |

El nocturno de `main` está en rojo: `thinknode_m5-inkhud` pasa del tamaño máximo por unos 2 KB (2.227 bytes en la
pasada del 2026-12-28).

## 2. Arreglos baratos, primero

1. Ejecutar en la PR las pruebas web y las de scripts (segundos).
2. Compilar en la PR un juego representativo de placas: `rak4631`, `t1000-e` (LR1110), `heltec-v3` (ESP32-S3),
   `thinknode_m1`, GAT562 y una placa justa de flash.
3. Presupuesto de tamaño: fallar si una placa queda por debajo del margen acordado.
4. Arreglar `thinknode_m5-inkhud`, para que el nocturno vuelva a significar algo.
5. Comparar la tabla de particiones de cada placa ESP32 con la de la release anterior: si cambia, se pierde la
   configuración al actualizar.

## 3. Qué migrar de ZephtaCore

### Se migra (adaptado)

| Origen                                                                                           | Qué aporta aquí                                                                    | Prioridad |
| ------------------------------------------------------------------------------------------------ | ---------------------------------------------------------------------------------- | --------- |
| `test_relay.py`: `candidate`, `repeat`, `off`, `region_deny`, `region_hot_toggle`, `persistence` | El repetidor MeshCore reenvía lo que debe, y nada cuando está apagado              | Alta      |
| `test_relay.py`: `chain`, `mixed_chain`, `diamond`, `route_recovery`, `collision_recovery`       | Varios saltos, colisiones y rutas que se rompen                                    | Media     |
| `test_relay.py`: `companion`, `interop`, `relayed_interop`, `channel_echo`                       | Compatibilidad con MeshCore oficial (el DM directo ya está hecho)                  | Alta      |
| `test_meshtastic_official.py`: `pair`, `relay`, `hop_limit_zero`, `dual_protocol`                | Compatibilidad con Meshtastic oficial y convivencia de los dos protocolos          | Alta      |
| `report.py`, `references.txt`, `update_references.py`                                            | Comparar cada candidata con la release anterior: latencia, duplicados, tamaño      | Media     |
| `meshbench-nightly.yml`, `ci_matrix.py`                                                          | Ejecutarlo solo, de noche (requiere runner macOS arm64)                            | Media     |
| `tests/web/docs-commands.test.js`                                                                | Que cada comando de `admin.commands.json` y la documentación exista en el firmware | Alta      |
| `tests/web/boards-manifest.test.js`                                                              | Que cada placa y opción del builder tenga su env                                   | Alta      |
| `test_hil.py`, `HIL_BENCH.md`                                                                    | Humo por USB sobre la placa real, con `/mtcl`                                      | Media     |
| `RELEASE_CRITERIA.md`                                                                            | Dos niveles: obligatorio (bloquea) e informativo                                   | Alta      |

### Se portan casos, no código

Las pruebas unitarias de ZephtaCore van contra código Zephyr y no compilan aquí. La mayoría de sus temas ya tienen
suite propia (contención, `route_hold`, `twin_guard`, regiones, cortafuegos, ping). Conviene repasar caso por caso
`contention_tests`, `dispatcher_tests`, `packet_tests` y `cli_reply_tests` (respuestas demasiado largas a un
llamante remoto) y añadir solo lo que falte.

### No aplica

BBS y room server (no existen aquí), drivers y parches de Zephyr (`sx126x_*`, `ztc_lr_*`, `ztc_sx_*`, USB ESP32),
formatos de preferencias y ficheros de ZephCore, KISS, `vsx`, sensores, pantallas, RadiaCode y el flasher web de
ZephtaCore (el nuestro ya tiene sus pruebas).

## 4. Pruebas propias que añadiría

Ordenadas por el daño que evitan.

| #   | Prueba                                                                                                        | Dónde                  | Por qué                                                                                                    |
| --- | ------------------------------------------------------------------------------------------------------------- | ---------------------- | ---------------------------------------------------------------------------------------------------------- |
| 1   | **Actualizar desde la release anterior** con admin, canales, LoRa, rol y vault configurados: todo sigue igual | MeshBench              | Es requisito que bloquea release. Hay que confirmar que el emulador conserva la flash al cambiar de imagen |
| 2   | Administración remota: lo autorizado funciona y **lo no autorizado se rechaza** (PKI, DM, canal Nexus)        | Nativa + MeshBench     | Un fallo aquí no se ve usando el nodo                                                                      |
| 3   | Arranque limpio y con configuración antigua, sin reinicios en bucle                                           | MeshBench              | El fallo más caro de recuperar                                                                             |
| 4   | DM MeshCore en los dos sentidos                                                                               | MeshBench (**hecho**)  |                                                                                                            |
| 5   | Cambios pendientes de LoRa: lo tocado mientras tanto se conserva                                              | Nativa + MeshBench     | Fallos reales encontrados en la última revisión                                                            |
| 6   | Fuzzing del parser de tramas MeshCore                                                                         | Nativa                 | Hay fuzz de paquetes Meshtastic, no de MeshCore                                                            |
| 7   | Todos los comandos `/mtcl` de la tabla responden y ninguno cuelga el nodo                                     | MeshBench              | Barato y muy amplio                                                                                        |
| 8   | Heap y LittleFS (`/mtcl RAM`, `/mtcl FS`) frente a la release anterior                                        | MeshBench              | Detecta fugas y crecimiento                                                                                |
| 9   | Soak de horas con tráfico de los dos protocolos                                                               | MeshBench, informativo | Fugas y bloqueos lentos                                                                                    |

## 5. Lo que la emulación no cubre

MeshBench solo emula `rak4631` (nRF52840 + SX1262). Quedan fuera ESP32, LR1110, BLE, bootloader/DFU, GPS, batería,
consumo y RF real. Tampoco corre el CryptoCell, así que no se pueden usar claves de canal de 16 bytes o menos: el
canal Meshtastic por defecto no se prueba aquí. No está comprobado que la radio virtual filtre por sync word; antes
de fiarse de una prueba de convivencia hay que añadir un control negativo que deba fallar.

Lista de placa por release (media hora, lo que solo se ve en hardware):

- T-1000E: recibir y enviar en Meshtastic y MeshCore.
- Heltec V3: actualizar desde la release anterior, comprobar que la configuración sigue y mandar un DM.
- M1 o GAT562: emparejar por BLE con las apps, posición GPS, batería y `VOLT`.
- Flashear una vez desde el flasher web.

## 6. Criterio para publicar

**Bloquea:** nativas, web, scripts, compilación y tamaño de las placas representativas, actualización sin pérdida de
configuración, permisos de administración remota y lista de placa.

**Informativo al principio:** relay, interoperabilidad y soak, hasta que den resultados estables varias noches
seguidas. El emulador va más lento que el tiempo real y puede fallar por colisiones que no son del firmware.

## 7. Orden de trabajo

1. Sección 2 (CI): pequeño y con el mayor retorno.
2. Pruebas 1, 2 y 3.
3. Interoperabilidad oficial Meshtastic y relay MeshCore.
4. Nocturno de MeshBench y comparación entre releases.
5. El resto.
