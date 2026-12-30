#!/usr/bin/env python3
"""Direct-message reception test between two Meshtacore nodes on USB, over Meshtastic and MeshCore.

See docs/board-test.md. Needs the meshtastic Python client 2.7 or newer.
"""

import argparse
import base64
import sys
import time

import meshtastic.serial_interface as serial_interface
from meshtastic import mesh_pb2, portnums_pb2
from pubsub import pub


def user_of(iface, num):
    return ((iface.nodesByNum or {}).get(num) or {}).get("user") or {}


def introduce(a, b):
    """Exchange public keys, which a direct message needs: send b's NodeInfo to a and ask for a's back."""
    num_a, num_b = a.myInfo.my_node_num, b.myInfo.my_node_num
    if user_of(a, num_b).get("publicKey") and user_of(b, num_a).get("publicKey"):
        return
    u = user_of(b, num_b)
    me = mesh_pb2.User(id=u["id"], long_name=u["longName"], short_name=u["shortName"])
    me.public_key = base64.b64decode(u["publicKey"])
    b.sendData(
        me,
        destinationId=num_a,
        portNum=portnums_pb2.PortNum.NODEINFO_APP,
        wantResponse=True,
    )
    time.sleep(15)


def run(src, dst, kind, to, count, gap, tag):
    got = {}

    def on_text(packet, interface):
        text = packet.get("decoded", {}).get("text") or ""
        head = f"{tag}-{kind}-"
        if interface is dst and head in text:  # MeshCore text may carry a prefix
            key = text[text.index(head) :].split()[0]
            got.setdefault(key, packet.get("rxRssi"))

    pub.subscribe(on_text, "meshtastic.receive.text")
    keys = [f"{tag}-{kind}-{i:03d}" for i in range(1, count + 1)]
    for key in keys:
        # MT: no ACK and no hops, so nothing retries or relays a lost frame (an ACK request restores the hop limit)
        extra = {"wantAck": True} if kind == "MC" else {"wantAck": False, "hopLimit": 0}
        src.sendData(
            key.encode(),
            destinationId=to,
            portNum=portnums_pb2.PortNum.TEXT_MESSAGE_APP,
            **extra,
        )
        time.sleep(gap)
    time.sleep(10)
    pub.unsubscribe(on_text, "meshtastic.receive.text")
    rssi = [r for r in got.values() if r is not None]
    span = f"{min(rssi)}..{max(rssi)} dBm" if rssi else "-"
    lost = [k for k in keys if k not in got]
    print(f"{kind}: {len(got)}/{count}  rssi {span}  lost {lost}")
    return len(got), count


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument(
        "--under-test",
        required=True,
        help="serial port of the node whose reception is measured",
    )
    p.add_argument("--peer", required=True, help="serial port of the other node")
    p.add_argument(
        "--under-test-mc",
        help="MeshCore contact id of the node under test, as the peer lists it (!4d......)",
    )
    p.add_argument(
        "--peer-mc",
        help="MeshCore contact id of the peer, as the node under test lists it",
    )
    p.add_argument(
        "--count",
        type=int,
        default=30,
        help="messages per protocol towards the node under test",
    )
    p.add_argument(
        "--back", type=int, default=12, help="messages per protocol back to the peer"
    )
    p.add_argument("--gap", type=float, default=8, help="seconds between messages")
    args = p.parse_args()

    dut = serial_interface.SerialInterface(args.under_test)
    peer = serial_interface.SerialInterface(args.peer)
    for node in (dut, peer):
        node.localNode.setTime()  # a node without time refuses to send MeshCore (NO_INTERFACE)
    time.sleep(3)
    introduce(peer, dut)
    if args.peer_mc or args.under_test_mc:
        # MeshCore contacts are saved at most once an hour, so a rebooted node may not know the other one
        for node in (dut, peer):
            node.sendText(
                "/mtcl MESHCORE ADVERT NOW", destinationId=node.myInfo.my_node_num
            )
            time.sleep(15)

    tag = f"HIL{int(time.time()) % 100000}"
    results = []
    for title, src, dst, mc, count in (
        ("peer -> node under test", peer, dut, args.under_test_mc, args.count),
        ("node under test -> peer", dut, peer, args.peer_mc, args.back),
    ):
        if count <= 0:
            continue
        print(title)
        results.append(
            run(src, dst, "MT", dst.myInfo.my_node_num, count, args.gap, tag)
        )
        if mc:
            results.append(
                run(src, dst, "MC", int(mc.lstrip("!"), 16), count, args.gap, tag)
            )
        tag += "b"
    dut.close()
    peer.close()
    # MT has no retry, so one stray loss on a busy channel is not a failure
    return 0 if all(total - ok <= max(1, total // 20) for ok, total in results) else 1


if __name__ == "__main__":
    sys.exit(main())
