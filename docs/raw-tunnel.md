# Raw MeshCore tunnel

Lets a phone app see MeshCore frames as heard and send its own. Off by default: `/mtc FEATURES RAW ON`, then `/mtc SAVE` to keep it.

## Wire format

`MeshPacket.encrypted`, so clients that do not know it see an undecryptable packet:

| Bytes | Field                          |
| ----- | ------------------------------ |
| 0-3   | `JRAW`                         |
| 4     | version, 1                     |
| 5     | type, 1 = MeshCore frame       |
| 6     | sequence, 1-255, one per frame |
| 7     | chunk index                    |
| 8     | chunk count, 1-2               |
| 9-    | chunk, at most 247 bytes       |

A frame is its chunks in order, at most 255 bytes. Every chunk but the last is full, and they are sent in order.

## Node to phone

Each MeshCore frame that passes the receive firewall, with `from` = the node, `to` = broadcast, `rx_time`, `rx_snr`, `rx_rssi`, `rx_frequency_error` and `rx_coding_rate`. Nothing is queued without a connected phone or when it would reach into the last quarter of the phone queue.

## Phone to node

The frame is sent as it is, within the MeshCore transmit gates (TX enabled, duty cycle, not in transparent mode). `OUTDROP NI` blocks ADVERTs, `OUTDROP PO` blocks ADVERTs carrying a position and `OUTDROP TR` blocks TRACE. Only a local client connection reaches this path. A packet starting with `JRAW` from a client is never sent as a Meshtastic packet, even with the feature off.
