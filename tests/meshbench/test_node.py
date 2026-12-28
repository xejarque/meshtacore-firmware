"""Opt-in: one Meshtacore RAK4631 image booted under MeshBench, driven through its API."""

import os
import shutil
import socket
import subprocess
import tempfile
import time
from datetime import timedelta
from pathlib import Path

import pytest

pytestmark = pytest.mark.skipif(
    not all(name in os.environ for name in ("MB_LAB", "MB_UF2", "MB_ELF")),
    reason="requires a prepared MeshBench lab and a rak4631 UF2 and ELF",
)

NM = os.environ.get(
    "MB_NM",
    str(
        Path.home()
        / ".platformio/packages/toolchain-gccarmnoneeabi/bin/arm-none-eabi-nm"
    ),
)


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait(what, check, seconds=240):
    deadline = time.monotonic() + seconds
    while not check():
        if time.monotonic() > deadline:
            pytest.fail(f"timed out waiting for {what}")
        time.sleep(0.5)


def symbol(elf, name):
    """Address of a demangled symbol, so the hooks follow each build."""
    for line in subprocess.check_output([NM, "-C", elf], text=True).splitlines():
        address, _, found = line.split(" ", 2) if line[:1] != " " else ("", "", "")
        if found == name:
            return int(address, 16)
    pytest.fail(f"{elf}: no symbol {name}")


class Node:
    def __init__(self, port, console):
        self.port = port
        self.console = console
        self.client = None
        self.replies = []
        self.refused = 0

    def boots(self):
        # The release image logs warnings and errors only; this one ends every boot of a board with no GPS.
        return self.console.read_bytes().count(b"GPS not detected")

    def connect(self):
        from meshtastic.tcp_interface import TCPInterface

        self.client = TCPInterface(
            hostname="127.0.0.1", portNumber=self.port, timeout=120
        )

    def close(self):
        if self.client:
            self.client.close()
            self.client = None

    def mtcl(self, command):
        """Send a local /mtcl command and return the node's reply."""
        me = self.client.myInfo.my_node_num
        mark = len(self.replies)
        # The phone API takes one text every 2 s of the node's clock, which the emulator runs slower than
        # ours: a refused text is sent again.
        for _ in range(6):
            time.sleep(3)
            refused = self.refused
            self.client.sendText("/mtcl " + command, destinationId=me)
            wait(
                f"reply to {command}",
                lambda refused=refused: len(self.replies) > mark
                or self.refused > refused,
                90,
            )
            if len(self.replies) > mark:
                return self.replies[mark]
        pytest.fail(f"{command}: refused by the phone rate limit six times")


@pytest.fixture
def node(monkeypatch, tmp_path):
    from meshbench import Board, Workbench
    from pubsub import pub

    lab = Path(os.environ["MB_LAB"]).resolve()
    image = Path(os.environ["MB_UF2"]).resolve()
    elf = str(Path(os.environ["MB_ELF"]).resolve())
    bin_dir = lab / "MeshBench.app/Contents/MacOS"
    port = free_port()
    home = tmp_path / "home"
    cache = home / "Library/Caches/meshbench"
    shutil.copytree(lab / "s140-6.1.1", cache / "softdevice/s140-6.1.1")
    monkeypatch.setenv("HOME", str(home))
    monkeypatch.setenv("RAK_RENODE", str(bin_dir / "renode"))
    monkeypatch.setenv("MESHBENCH_RENODE", str(Path(__file__).with_name("renode")))
    monkeypatch.setenv("MESHBENCH_RENODE_SUPPORT", str(bin_dir / "renode-support"))
    monkeypatch.setenv("MB_API_NODES", f"A={port}")
    monkeypatch.setenv(
        "MB_NO_BLUETOOTH", f"{symbol(elf, 'setBluetoothEnable(bool)'):#x}"
    )
    out = lab / "results" / "node"
    out.mkdir(parents=True, exist_ok=True)
    result = Node(port, cache / "nodefs/A/console.log")

    def on_text(packet, interface):
        text = packet["decoded"].get("text", "")
        if packet["from"] == interface.myInfo.my_node_num and not text.startswith(
            "/mt"
        ):
            result.replies.append(text)

    packets = (out / "packets.log").open("w")

    def on_packet(packet, interface):
        decoded = packet.get("decoded", {})
        detail = decoded.get("routing", {}).get("errorReason") or decoded.get(
            "text", ""
        )
        print(
            f"{time.monotonic():.1f} {decoded.get('portnum')} {detail!r}",
            file=packets,
            flush=True,
        )
        if detail == "RATE_LIMIT_EXCEEDED":
            result.refused += 1

    pub.subscribe(on_text, "meshtastic.receive.text")
    pub.subscribe(on_packet, "meshtastic.receive")
    try:
        with tempfile.TemporaryDirectory(dir="/tmp") as sock, (out / "engine.log").open(
            "w"
        ) as log:
            with Workbench.headless(
                binary=str(bin_dir / "meshbench-bin"),
                socket=f"{sock}/mb.sock",
                stderr=log,
            ) as wb:
                wb.project.new()
                build = wb.firmware.import_(
                    str(image),
                    "repeater",
                    board=Board.RAK_4631,
                    label="meshtacore",
                    dialect="none",
                )
                wb.nodes.place(
                    "A", board=Board.RAK_4631, lat=56.19, lon=-3.18
                ).set_firmware(build, apply=False)
                wb.sim.start(firmware_wait=timedelta(minutes=3))
                wait("first boot", lambda: result.boots() >= 1)
                result.connect()
                yield result
    finally:
        pub.unsubscribe(on_text, "meshtastic.receive.text")
        pub.unsubscribe(on_packet, "meshtastic.receive")
        packets.close()
        result.close()
        if result.console.exists():
            shutil.copyfile(result.console, out / "console.log")


def reboot(node):
    """Restart the node through /mtcl and reconnect once it has booted."""
    boots = node.boots()
    node.mtcl("REBOOT")
    node.close()  # boot logs reach the console only while no client holds the API
    wait("next boot", lambda: node.boots() > boots, 600)
    node.connect()


def test_command_is_answered(node):
    assert "MESHTACORE" in node.mtcl("VERSION")


def test_hop_mask_survives_a_reboot(node):
    node.mtcl("HOPMASK 5 3")
    assert "saved and verified" in node.mtcl("SAVE")
    reboot(node)
    assert "S:5, L:3" in node.mtcl("HOPMASK")


def test_admin_key_survives_a_reboot(node):
    key = bytes(range(32, 64))  # any 32 bytes: only its persistence is checked
    local = node.client.localNode
    local.localConfig.security.admin_key.append(key)
    local.writeConfig("security")
    time.sleep(10)  # let the node store it before the restart
    reboot(node)
    assert key in node.client.localNode.localConfig.security.admin_key
