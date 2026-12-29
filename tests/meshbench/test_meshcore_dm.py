"""Opt-in: direct messages between Meshtacore and an official MeshCore USB companion."""

import json
import time

import pytest
from lab import bench, needs_lab, start, wait

pytestmark = needs_lab

# The radio a ZephtaCore repeater uses out of the box. The engine times frames by its preset, and
# companion.connect sends that radio to the companion.
PRESET = "Portugal 868"
RADIO = {
    "use_preset": False,
    "bandwidth": 62,
    "spread_factor": 7,
    "coding_rate": 6,
    "override_frequency": 869.618,
}


def tune(node):
    """Set the region and radio of a fresh node, which restarts it."""
    from meshtastic.protobuf import config_pb2

    local = node.client.localNode
    # A fixed key: generating one once the region is set hung the official firmware in this emulator.
    local.localConfig.security.private_key = bytes([1]) * 32
    local.writeConfig("security")
    local.setOwner("MbNode", "MB")
    lora = local.localConfig.lora
    lora.region = config_pb2.Config.LoRaConfig.RegionCode.EU_868
    for field, value in RADIO.items():
        setattr(lora, field, value)
    boots = node.boots()
    local.writeConfig("lora")
    node.wait_boot(boots)
    assert (
        node.client.localNode.localConfig.lora.region
        == config_pb2.Config.LoRaConfig.RegionCode.EU_868
    )
    node.client.localNode.setTime()  # MeshCore stamps its messages with the wall clock


@pytest.mark.parametrize("first", ["companion", "node"])
def test_direct_messages_both_ways(first, monkeypatch, tmp_path):
    from meshbench import Board, Kind, Role

    case = f"meshcore_dm_{first}_first"
    with bench(monkeypatch, tmp_path, case, companions=("Peer",)) as (wb, node, out):
        peer_build = wb.firmware.import_(
            str(out.parent.parent / "peer.uf2"),
            Role.COMPANION_RADIO_USB,
            board=Board.RAK_4631,
            label="meshcore-companion",
            dialect="none",
        )
        wb.nodes.place(
            "Peer", kind=Kind.COMPANION, board=Board.RAK_4631, lat=56.19, lon=-3.17
        ).set_firmware(peer_build, apply=False)
        wb.call("radio.preset", {"preset": PRESET})
        wb.call("link.pin", {"a": "A", "b": "Peer", "loss_db": 95})
        start(wb, node)
        tune(node)

        def peer():
            return wb.call("companion.state", {"node": "Peer"})

        def peer_shows(fragment):
            return any(fragment in line for line in peer()["recent"] or [])

        wb.call("companion.connect", {"node": "Peer"})
        wait(
            "companion session",
            lambda: peer().get("name") and peer().get("freq_khz") == 869618,
            240,
        )
        peer_name = peer()["name"]

        def quiet():
            # LoRa is half duplex: an advert sent while the other end transmits is lost.
            now = wb.sim.state().now_ms
            return all(
                now - event.at_ms > 5000
                for event in wb.events.recent(100)
                if event.kind == "tx"
            )

        def contact():
            # A MeshCore contact is a synthetic node numbered 0x4Dxxxxxx, under the name it advertised.
            for found in node.client.nodes.values():
                if (
                    found["num"] >> 24 == 0x4D
                    and found.get("user", {}).get("longName") == f"{peer_name} (MC)"
                ):
                    return found["num"]
            return None

        # Each side learns the other from a signed advert, sent again if it went unheard.
        for _ in range(4):
            wait("quiet channel", quiet, 240)
            wb.call("companion.advert", {"node": "Peer", "flood": True})
            deadline = time.monotonic() + 45
            while contact() is None and time.monotonic() < deadline:
                time.sleep(1)
            if contact() is not None:
                break
        assert contact() is not None, "the node never learned the companion"
        number = contact()
        (out / "contact.json").write_text(
            json.dumps({"peer": peer_name, "num": number})
        )
        wait("quiet channel", quiet, 240)
        node.mtcl("MESHCORE ADVERT NOW")

        def peer_knows_node():
            wb.call("companion.refresh", {"node": "Peer"})
            time.sleep(2)
            return peer_shows("contact: MbNode")

        wait("node among the companion's contacts", peer_knows_node, 240)

        def from_companion(text):
            wait("quiet channel", quiet, 240)
            command = f"msg MbNode {text}"
            wb.call("console.cli", {"node": "Peer", "command": command})
            wait(f"{text} at the node", lambda: (number, text) in node.texts, 240)
            delivered = f": {text}"
            wait(
                f"ACK of {text} at the companion",
                lambda: any(
                    "delivered to MbNode" in line and line.endswith(delivered)
                    for line in peer()["recent"] or []
                ),
                240,
            )

        def from_node(text):
            wait("quiet channel", quiet, 240)
            sent = node.send(
                text,
                number,
                lambda packet: any(r[0] == packet for r in node.routing),
                wantAck=True,
            )
            wait(
                f"{text} at the companion", lambda: peer_shows(f"message: {text}"), 240
            )
            wait(
                f"ACK of {text} at the node",
                lambda: any(r[0] == sent and r[2] == "NONE" for r in node.routing),
                240,
            )

        try:
            # Whoever writes first has no path yet and floods; the later texts go direct.
            if first == "companion":
                from_companion("mb-pong")
                from_node("mb-ping")
            else:
                from_node("mb-ping")
                from_companion("mb-pong")
            from_companion("mb-again")
        finally:
            state = peer()
            state["engine_ms"] = wb.sim.state().now_ms
            (out / "companion.json").write_text(json.dumps(state, indent=2))
