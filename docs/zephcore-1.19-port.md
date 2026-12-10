# Port de ZephCore 1.18.3 y 1.19.0 a Meshtacore

Rama `xejarque/update-zephcore-core`. Base `885a55d02`, 6 commits. Fecha: 2026-12-10.

Este documento resume qué ha cambiado, por qué, y en qué se apoya la afirmación de que no rompe nada. El diseño
detallado de cada pieza está en [meshcore.md](meshcore.md); la tabla "ZephCore base" de ese documento lista lo
portado y lo descartado.

## Contexto

La parte MeshCore de este firmware (relé, cola, acceso al canal, companion) seguía el diseño de ZephCore **1.18.2**.
Desde entonces ZephCore ha publicado **1.18.3** (2026-12-01) y **1.19.0** (2026-12-07, commit `0076c921`): 78
commits con un modelo nuevo de acceso al canal, CAD adaptativo, arreglos de drivers, twin guard, rutas en el
companion y RouteHold. ZephtaCore ya los tiene (`1.19.0-ztc.1`). Este port trae a Meshtacore todo lo que aplica a
un firmware Meshtastic, lo más fiel posible a ZephCore.

Regla de convivencia (la misma que ZephtaCore, ADR 0019): **los frames Meshtastic conservan su propia ventana de
contención y sus propias tablas de CAD**. Todo lo nuevo afecta solo al tráfico MeshCore, salvo los arreglos de
driver, que mejoran la radio para los dos protocolos.

## Commits

| Commit      | Qué                                                                                        |
| ----------- | ------------------------------------------------------------------------------------------ |
| `3965db443` | Acceso al canal del relé (1.18.3), `cad.ceiling`, contadores LBT y guardas del relé        |
| `5d181af26` | Arreglos de driver SX126x, LR11x0 y LR2021                                                 |
| `5ca15599b` | CAD adaptativo para el LBT de MeshCore                                                     |
| `3961a52c7` | Companion: rutas, 3 intentos y RouteHold                                                   |
| `bc1e39d9b` | Documentación (`meshcore.md`, README, licencias)                                           |
| `3e82d5914` | Arreglos tras la revisión: anclaje del CAD en el arranque y casos flood/relé del companion |

## Qué ha cambiado y por qué

### 1. Acceso al canal del relé MeshCore (modelo 1.18.3)

**Antes.** El relé esperaba un retardo aleatorio fijo tras un canal ocupado, alargaba la espera cada vez que oía un
duplicado (`onDupeHeard`) y aplicaba un factor de flood adaptativo. El retardo contaba desde que el hilo del relé
se enteraba de la recepción, no desde que terminaba de verdad.

**Ahora.**

- El **slot** es lo que dura el CAD más 3 ms de cambio RX→TX (mínimo 10 ms). Un reintento sortea entre 10 slots, o
  entre `clamp(2·est+2, 10, 64)` cuando el estimador de contención tiene muestras.
- Los reintentos y los reenvíos cuentan **desde el fin de la última recepción** (también las que llegan con error
  de CRC o de cabecera), no desde cuando el hilo la procesó.
- Una **espera global** bloquea toda la cola MeshCore. Se guarda como inicio más duración, así que no se queda
  atascada cuando `millis()` da la vuelta a los 49 días (el fallo de los 25 días de ZephCore no se puede dar).
- Desaparecen la extensión por duplicado y el factor de flood adaptativo, como en ZephCore. El estimador de
  contención se queda, con el arreglo de `74a7e87e` (decae al menos un paso).
- **Puerta final**: justo antes de transmitir se comprueba otra vez que la radio no esté recibiendo.
- Un **CAD que falla** no es un "canal libre": MeshCore reintenta un slot después y no transmite.

**Por qué.** Contar desde el fin real de la recepción hace que todos los repetidores que oyeron el mismo paquete
sorteen sobre la misma referencia de tiempo, así que se reparten los slots en vez de pisarse. La extensión por
duplicado alargaba las esperas sin reducir colisiones, y ZephCore la quitó por eso.

### 2. `cad.ceiling` y contadores LBT (1.19.0)

- Un frame MeshCore que lleva entre 5 y 59 s (15 por defecto) retenido por canal ocupado sale **sin CAD**. Una
  recepción en curso lo sigue reteniendo.
- Contadores de LBT (racha, máximo, libres, ocupados, errores, puerta, slot, CAD) con `LBT CLEAR`.
- Comandos nuevos: `/mtcl MESHCORE CEILING`, `LBT [CLEAR]`, `TXDELAY`, `TWIN [ON|OFF]`.

**Por qué.** En un canal con ruido constante o con un CAD demasiado sensible, el relé podía quedarse callado
indefinidamente. El techo garantiza que el frame sale, y los contadores permiten ver en el nodo si el canal está
realmente ocupado o el CAD está dando falsos positivos.

### 3. Guardas del relé

| Guarda                  | Qué hace                                                                                   | Por qué                                                                           |
| ----------------------- | ------------------------------------------------------------------------------------------ | --------------------------------------------------------------------------------- |
| Twin guard              | No vuelve a hacer flood de una copia dañada (unos bits distintos) de un flood ya reenviado | Una copia corrupta tiene otro hash y el dedupe no la para: se reenviaba dos veces |
| ACK y PATH primero      | Los ACK y PATH por flood salen con prioridad de directo                                    | Son los que cierran una entrega; retrasarlos provoca reintentos y más tráfico     |
| TRACE                   | Se para tras 4 visitas y comprueba la entrada de hash completa                             | Evita bucles de TRACE                                                             |
| Fallos de MAC           | 4 fallos en 5 minutos bloquean un hash de origen                                           | Corta el coste de descifrar tráfico basura repetido                               |
| Claves de orden pequeño | Se rechazan en adverts y en el secreto compartido                                          | Una clave Ed25519 débil da un secreto predecible                                  |

### 4. Drivers de radio

- **SX126x**: el parche de sensibilidad RX 0x8B5 se vuelve a aplicar en `reconfigure()`. Un sueño ligero (recarga
  de NodeDB) lo perdía y la radio quedaba con menos sensibilidad hasta el siguiente reinicio. Mejora los dos
  protocolos.
- **SX126x, LR11x0 y LR2021**: un CAD que acaba con error se marca (`noteCadScanFailed`). MeshCore no transmite;
  Meshtastic sigue tratándolo como canal libre, igual que antes.
- **LR2021**: las tablas de PA medidas por Semtech pasan a ser las de por defecto en las dos bandas (LF -9..22 dBm,
  HF -19..12 dBm). Las placas con `LR2021_CUSTOM_PA_TABLE` (rak3401_lr2021, promicro_diy_tcxo) conservan su tabla
  dentro de la banda para la que está calibrada.
- **LR2021 sin TCXO**: el chip compensa la deriva del cristal en TX (`SetTempCompCfg` relativo), y se vuelve a
  enviar tras cada reset. RadioLib aún no expone el comando, así que lo añade `LR2021Radio`.

### 5. CAD adaptativo (solo para el LBT de MeshCore)

Port de `CadController` y `NoiseFloorEstimator` de 1.19.0, con los arreglos de 1.18.3:

- Una media móvil del ruido de fondo, a partir de ráfagas de RSSI tomadas con la radio en reposo.
- Cada 15 s, con el canal tranquilo, una sonda CAD. La recepción que la sigue la clasifica: paquete, nada, o
  preámbulo o cabecera que no se llegó a decodificar (señal real pero débil, no un falso positivo).
- Un escalón de seguridad y un controlador en escalera aprenden un desplazamiento (-8..12) sobre la tabla `detPeak`
  base de cada familia de radio. Un minuto seguido de rechazos lo relaja un paso.
- El desplazamiento y su base se guardan en la config MeshCore. Un cambio de modem los reinicia.
- Comando: `/mtcl MESHCORE CAD [AUTO ON|OFF | OFFSET | PROBE | BUSYCAP | RESET]`.

**Por qué.** Un umbral de CAD fijo es demasiado sensible en un sitio ruidoso (el relé no transmite nunca) o
demasiado sordo en uno tranquilo (transmite encima de otros). El controlador busca el punto de cada sitio.
**Meshtastic sigue usando sus propias tablas de CAD**: solo el escaneo previo a un frame MeshCore usa el valor
aprendido.

### 6. Companion: rutas, intentos y RouteHold (1.19.0)

**Antes.** Los DM salían siempre por flood, se esperaba el ACK 30 s fijos y no había reintentos (la app Meshtastic
no reintenta). Las rutas que mandaban los contactos no se aprendían, y un ACK que llegaba por ruta se descartaba
(la comprobación exigía 4 bytes exactos y MeshCore manda 6).

**Ahora.**

- **Aprende la ruta** de cada contacto a partir de sus path returns y manda los DM directos por ella.
- **3 intentos, como la app MeshCore**: el mismo timestamp, el número de intento en los bits 0-1 de los flags. Con
  ruta, los intentos 1 y 2 van directos y el 3.º va por flood y olvida la ruta. Sin ruta, tres floods. El fallo se
  comunica a la app tras el último intento.
- **Esperas de ZephCore**: flood `500 + 24·airtime`; directo `500 + (6·airtime + 250)·(saltos + 1)`.
- **RouteHold** (8 entradas, huella FNV-1a de la ruta): una ruta que ha entregado se mantiene frente a path returns
  posteriores hasta que fallan dos textos directos seguidos.
- **TextRepeats** (8 entradas): la primera repetición de un texto ya recibido hace flood del ACK y libera la ruta,
  porque significa que el ACK directo no llegó.
- Respuestas como en `BaseChatMesh`: a un texto por flood, un path return con el ACK; a uno directo, un ACK por
  nuestra ruta; a un path return por flood, nuestra ruta por la que trajo; a un ACK por flood con ruta conocida,
  nuestra ruta otra vez.
- Los path returns solo llevan RESPONSE, ACK o el relleno 0xFF. Los ACK son de 6 bytes y se acepta cualquiera de 4
  o más.
- El reinicio de rutas es solo automático: no hay comando, y borrar un nodo no reinicia nada.

**Por qué.** Un DM directo ocupa el canal en unos pocos repetidores en lugar de en toda la malla, y llega antes. Los
reintentos y los ACK de 6 bytes hacen que la entrega con un contacto MeshCore real funcione como en la app MeshCore.

### 7. Lo que no se ha portado

| Pieza de ZephCore                                           | Motivo                                                                                   |
| ----------------------------------------------------------- | ---------------------------------------------------------------------------------------- |
| Ciclo de trabajo en RX y DIO en sueño (SX126x, LR11xx)      | Este firmware escucha de forma continua                                                  |
| Validación de ancho de banda por radio                      | `/mtc LORA` acepta una lista fija y RadioLib rechaza el resto                            |
| Limpiar `HF_XOSC_START_ERR` y SNR en cuartos de dB (LR11x0) | RadioLib ya hace las dos cosas                                                           |
| Presupuesto de duty cycle, factor de airtime, `tempradio`   | MeshCore usa aquí el `airTime` de Meshtastic; no hay factor ni radio temporal            |
| Forwarder de dos radios, OTA, placas, multicliente, e-paper | No forman parte de este firmware                                                         |
| Clock slew (ADR 0013)                                       | Decisión: MeshCore y Meshtastic comparten un solo reloj, el de Meshtastic. Ver _Límites_ |

### 8. Arreglos tras el code review de la PR

El code review (nivel alto) encontró 10 fallos. Todos están corregidos:

| Fallo                                                                         | Arreglo                                              |
| ----------------------------------------------------------------------------- | ---------------------------------------------------- |
| Un envío forzado por `cad.ceiling` transmitía con la radio en RX              | Se pasa a standby antes de transmitir                |
| El CAD adaptativo, sin config guardada, creaba una que tapaba los `USERPREFS` | La config nueva parte de los valores de fábrica      |
| Cada copia por flood de un path return se aprendía y respondía otra vez       | Solo cuenta la primera                               |
| Un DM reintentado aparecía 2-3 veces en la app                                | Los reintentos solo se vuelven a confirmar con ACK   |
| Si fallaba el arranque del TX, el relé reintentaba cada milisegundo           | Espera un slot                                       |
| Un flood retenido caducaba a los 10 s, antes que el `cad.ceiling` de 15 s     | Se conserva hasta que el techo ha podido sacarlo     |
| Las copias de un solo mensaje ilegible bloqueaban a un contacto 5 minutos     | Cada mensaje cuenta una vez                          |
| El CAD adaptativo seguía aprendiendo en FSK/FLRC                              | Se detiene mientras el modem alternativo está activo |
| Un DM que no se podía encolar hacía fallar a otro más antiguo                 | El hueco se ocupa solo si se encola                  |
| La espera del ACK empezaba al encolar, no al transmitir                       | Empieza cuando el frame sale al aire                 |

Los arreglos de companion y repetidor tienen test. Los tres que dependen de la radio real (standby en el envío
forzado, espera tras un TX fallido y pausa del CAD en FSK/FLRC) y el de `USERPREFS` no tienen test nativo.

## Por qué no rompe nada

### El tráfico Meshtastic no cambia

- Todo el código nuevo de la ruta de recepción está dentro de `#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER`. Una placa
  sin MeshCore compila lo mismo que antes.
- `RadioLibInterface::onNotify`, la ventana de contención de Meshtastic y sus tablas de CAD no se han tocado.
- La única diferencia en la transmisión Meshtastic es indirecta: el hold-off que MeshCore aplicaba tras cada TX
  (`afterTransmit`) desaparece, porque ZephCore ya no lo tiene. Eso solo afecta a cuándo sale el siguiente frame
  MeshCore.
- Los dos cambios de driver que alcanzan a Meshtastic son mejoras: el parche 0x8B5 ya no se pierde tras un sueño
  ligero, y en LR2021 la potencia real se acerca más a la pedida gracias a la tabla de Semtech. Un CAD con error
  sigue siendo "libre" para Meshtastic, como antes.

### Los datos guardados siguen valiendo

- **Config MeshCore**: pasa a la versión 4, pero `MeshCoreConfig::decode` sigue leyendo las versiones 1, 2 y 3. Los
  campos nuevos toman sus valores por defecto. Lo cubren los tests de `test_meshcore_config`.
- **Rutas de contactos**: `outPathLen` pasa a ser el byte codificado de MeshCore (2 bits de tamaño de hash y 6 de
  saltos). Con hash de 1 byte, el único que había, ese byte coincide con el número de saltos, así que los ficheros
  de nodos guardados se leen igual.
- El desplazamiento del CAD aprendido se guarda junto con la base contra la que se aprendió. Si la base cambia (otro
  modem u otra radio), se descarta en lugar de aplicarse mal. El arreglo `3e82d5914` evita además guardarlo contra
  una base aún desconocida durante el arranque.

### Las placas con tabla propia conservan su calibración

`rak3401_lr2021` y `nrf52_promicro_diy_tcxo` siguen usando su tabla de PA en 500-1000 MHz. Solo cambia el
comentario de su `pa_table.h`.

### Tests

Tests nativos (Docker), todos en verde:

| Suite                                  | Tests | Qué cubre                                                                |
| -------------------------------------- | ----- | ------------------------------------------------------------------------ |
| `test_meshcore_channel_access` (nueva) | 18    | Slots, ventana, fin de RX, espera global, techo, contadores              |
| `test_meshcore_relay_guards` (nueva)   | 8     | Twin guard, fallos de MAC, claves de orden pequeño                       |
| `test_meshcore_cad` (nueva)            | 35    | Ruido de fondo, sondas, escalera, base y persistencia del desplazamiento |
| `test_meshcore_route_hold` (nueva)     | 10    | RouteHold, TextRepeats, huella de ruta                                   |
| `test_meshcore_companion`              | 124   | Codec, rutas, 3 intentos, ACK de 6 bytes, path returns, repeticiones     |
| `test_meshcore_repeater`               | 99    | Relé completo con el modelo nuevo                                        |
| `test_meshcore_config`                 | 23    | Config v4 y lectura de v1-v3                                             |
| `test_radiolib_drivers`                | 33    | Tablas de PA de LR2021 y bandas                                          |

También pasan `node_store`, `node_file`, `repeater_names` y `nodedb_blocked`: 183/183 junto con `route_hold`.

En `test_meshcore_companion` se arregló un fallo de los propios tests que ya existía antes del port: cada fixture
creaba un `NodeDB` que añadía otra copia del nodo propio hasta llenar la base. Ahora `setUp` borra `nodes.proto`.

### Builds limpios

| Placa                                         | Radio             | RAM    | Flash  |
| --------------------------------------------- | ----------------- | ------ | ------ |
| GAT562 (`gat562_mesh_trial_tracker`)          | SX1262            | 40,2 % | 89,7 % |
| ThinkNode M1 (`thinknode_m1_meshcore_slim`)   | SX1262            | 39,1 % | 90,4 % |
| T1000-E (`tracker-t1000-e`)                   | LR1110            | 41,9 % | 80,2 % |
| RAK3401 LR2021 (`rak3401-lr2021`)             | LR2021            | 40,3 % | 92,6 % |
| ProMicro DIY TCXO (`nrf52_promicro_diy_tcxo`) | LR2021            | 39,5 % | 86,2 % |
| Heltec V3 (`heltec-v3`)                       | SX1262 (ESP32-S3) | 55,6 % | 67,3 % |
| CutreTech (`cutretech-esp32s3-lr2021`)        | LR2021 (ESP32-S3) | 2,2 %  | 65,0 % |
| Meshnology W12 (`meshnology_w12`)             | ESP32-S3          | 59,0 % | 36,5 % |

## Por qué funciona mejor que antes

- **Menos colisiones en el relé**: todos los repetidores sortean slots desde el mismo instante (el fin de la
  recepción) y con una ventana que crece con la contención real.
- **El relé no se queda mudo**: `cad.ceiling` saca el frame aunque el canal parezca ocupado sin fin, y el CAD
  adaptativo corrige el umbral en sitios ruidosos.
- **Menos tráfico duplicado**: el twin guard frena las copias dañadas y los ACK/PATH salen antes, así que hay menos
  reintentos.
- **DM más fiables y más baratos**: van por la ruta aprendida, se reintentan como en la app MeshCore y los ACK de
  contactos MeshCore por ruta ya no se pierden.
- **Radio más sensible y más estable**: el parche 0x8B5 no se pierde, el LR2021 da la potencia que se le pide y,
  sin TCXO, no deriva con la temperatura.
- **Más visibilidad**: `LBT`, `TXDELAY`, `TWIN` y `CAD` muestran en el nodo lo que hace el acceso al canal.

## Límites y riesgos que quedan

- **Sin prueba en placa todavía.** Falta el banco en la GAT562: flashear, `/mtcl RAM` y `/mtcl FS`, estado del CAD,
  contadores LBT, twin guard y DM con ruta aprendida contra un nodo MeshCore real. No va a main sin esa prueba.
- **Reloj atrasado.** MeshCore usa el reloj de Meshtastic tal cual. Si una fuente mejor corrige un reloj que iba
  adelantado, los nodos MeshCore ignoran nuestros adverts (y los logins a repetidores) como repeticiones durante el
  tiempo que el reloj iba adelantado. ZephCore desliza el reloj; aquí se descartó a propósito para tener un solo
  reloj. **Este límite ya existía antes del port y no cambia con él**: en la base `885a55d02` el advert ya tomaba la
  hora de `getValidTime(RTCQualityDevice)` y el companion ya descartaba los adverts con una hora anterior a la
  última aceptada. El diff de la rama no toca nada de la hora.
- **Margen de flash**: la RAK3401 LR2021 queda al 92,6 % y la M1 al 90,4 %.
- **LR11x0 y LR2021 solo probados con tests de host y build**, sin placa.
- La tabla de PA de Semtech cambia la potencia real del LR2021 fuera de las bandas con tabla propia: es más
  correcta, pero distinta de la que daba RadioLib.

## Cómo verificarlo

```bash
./bin/test-native-docker.sh -f test_meshcore_channel_access
./bin/test-native-docker.sh -f test_meshcore_cad
./bin/test-native-docker.sh -f test_meshcore_companion
rm -rf .pio/build/gat562_mesh_trial_tracker && ~/.platformio/penv/bin/pio run -e gat562_mesh_trial_tracker
```

En el nodo: `/mtcl MESHCORE LBT`, `/mtcl MESHCORE TXDELAY`, `/mtcl MESHCORE CAD`, `/mtcl MESHCORE TWIN`,
`/mtcl RAM`, `/mtcl FS`.
