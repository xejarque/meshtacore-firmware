# Prueba en placa: recepción, actualización y administración remota

Complementa el plan de pruebas de la PR #149. Cubre lo que la emulación no ve, en especial la recepción alterna Meshtastic/MeshCore de los LR11x0.

## Qué hace falta

- El nodo a probar (para los LR11x0, una T1000-E) y un compañero con Meshtacore, los dos por USB y **juntos**. La señal muy fuerte es precisamente el caso que fallaba con la palabra de sincronía fija.
- Los dos con la misma radio y los mismos canales.
- El cliente Python de meshtastic 2.7 o posterior.

## 1. Actualizar sin perder la configuración

1. Antes de grabar, guardar: `get_config` completo, la URL de canales y las respuestas de `/mtcl INFO`, `FEATURES`, `FIREWALL`, `ROLE`, `VOLT`, `MCGAP`, `MCRATE`, `HEALTH` y `FS`.
2. Grabar **sin borrado**.
3. Comparar. No debe cambiar nada salvo la versión. Las claves se comparan, nunca se imprimen.
4. Reiniciar y comparar otra vez.

## 2. Recepción

```bash
python scripts/hil_link_test.py --under-test /dev/cu.AAA --peer /dev/cu.BBB \
    --under-test-mc '!4d......' --peer-mc '!4d......'
```

Los identificadores MeshCore salen de `/mtcl MESHCORE CONTACTS` en el otro nodo (tras `/mtcl MESHCORE ADVERT NOW`). Por defecto son 30 mensajes de cada protocolo hacia el nodo probado y 12 de vuelta.

En el nodo probado, `/mtcl MESHCORE INFO` debe decir `sync dynamic 0x2B->0x12`.

Los mensajes Meshtastic van sin confirmación y sin saltos, así que una pérdida suelta es normal. Los MeshCore pueden repetirlos los repetidores: si el RSSI es mucho más débil que el del resto, se perdió el directo y llegó una copia.

### Referencia: 2.8.401, T1000-E y GAT562 juntas (2026-12-30)

| Sentido             | Meshtastic | MeshCore | RSSI         |
| ------------------- | ---------- | -------- | ------------ |
| GAT562 → T1000-E    | 29/30      | 30/30    | -10..-8 dBm  |
| T1000-E → GAT562    | 11/12      | 30/30    | -38..-17 dBm |
| Script, ambos modos | 12/12      | 12/12    | -18..-8 dBm  |

Antes del arreglo (2.8.201, híbrido fijo `0x1B`) la T1000-E no recibía ningún MeshCore directo fuerte. La 2.8.303 dio 84/84 mensajes directos.

El código de la recepción alterna (`LR11x0Interface`, `LrDualSync.h`) es idéntico entre la 2.8.303 y la 2.8.401:

```bash
git diff --stat <release probada> HEAD -- 'src/mesh/LR11x0*' src/mesh/LrDualSync.h src/mesh/RadioLibInterface.cpp
```

## 3. Administración remota

1. Sin clave: `meshtastic --port <compañero> --dest '!<probado>' --get lora.hop_limit` debe dar `ADMIN_PUBLIC_KEY_UNAUTHORIZED`.
2. Añadir la clave pública del compañero a `security.admin_key` del nodo probado.
3. Leer, cambiar un valor, comprobarlo en el propio nodo y devolverlo.
4. Quitar la clave y repetir el paso 1. Guardar `security` reinicia el nodo.

## Tropiezos que no son fallos

| Síntoma                                                            | Causa                                                                                     | Qué hacer                              |
| ------------------------------------------------------------------ | ----------------------------------------------------------------------------------------- | -------------------------------------- |
| El mensaje directo Meshtastic no sale (`PKI_SEND_FAIL_PUBLIC_KEY`) | El que envía no tiene la clave pública del otro                                           | Intercambiar NodeInfo                  |
| MeshCore no sale (`NO_INTERFACE`)                                  | El nodo no tiene hora (sin GPS dentro de casa)                                            | Ponerle la hora desde el cliente       |
| No llega ningún MeshCore tras reiniciar                            | Los contactos se guardan como mucho una vez por hora                                      | `/mtcl MESHCORE ADVERT NOW` en los dos |
| Un mensaje pide salir sin saltos y sale con 7                      | El firmware repone el límite si lleva `want_ack`                                          | Enviar sin confirmación                |
| `/mtcl HEALTH` dice `Loop: N boots, TX held`                       | Varios reinicios en menos de 30 min: se retrasan los anuncios periódicos, no los mensajes | Nada                                   |

El contador `DM rx/tx/ack` de `/mtcl MESHCORE STATS FULL` manda sobre lo que vea el cliente USB: en una tanda el firmware confirmó 12 de 12 y al script solo llegaron 10, sin causa conocida.

## Grabar la GAT562

Si falta `nrfutil`, la placa se queda en DFU serie sin unidad UF2 y con la configuración intacta. Se graba con el `adafruit-nrfutil` de PlatformIO, sin borrar:

```bash
python ~/.platformio/packages/tool-adafruit-nrfutil/adafruit-nrfutil.py dfu serial \
    --package .pio/build/gat562_mesh_trial_tracker/firmware-*.zip -p <puerto> -b 115200 --singlebank
```
