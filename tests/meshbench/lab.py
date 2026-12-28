"""MeshBench plumbing shared by the Meshtacore cases."""

import os
import shutil
import socket
import subprocess
import tempfile
import time
from contextlib import contextmanager
from datetime import timedelta
from pathlib import Path

import pytest

needs_lab = pytest.mark.skipif(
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
    """The Meshtacore node, as its API client and its console show it."""

    def __init__(self, port, console):
        self.port = port
        self.console = console
        self.client = None
        self.texts = []  # (from, text) received by the API
        self.routing = []  # (request id, from, error reason)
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

    def num(self):
        return self.client.myInfo.my_node_num

    def replies(self):
        return [t for f, t in self.texts if f == self.num() and not t.startswith("/mt")]

    def send(self, text, destination, answered, **options):
        """Send a text and wait for answered(packet id); returns the packet id."""
        # The phone API takes one text every 2 s of the node's clock, which the emulator runs slower than
        # ours: a refused text is sent again.
        for _ in range(6):
            time.sleep(3)
            refused = self.refused
            sent = self.client.sendText(text, destinationId=destination, **options).id
            wait(
                f"answer to {text}",
                lambda sent=sent, refused=refused: answered(sent)
                or self.refused > refused,
                120,
            )
            if answered(sent):
                return sent
        pytest.fail(f"{text}: refused by the phone rate limit six times")

    def mtcl(self, command):
        """Send a local /mtcl command and return the node's reply."""
        mark = len(self.replies())
        self.send("/mtcl " + command, self.num(), lambda _: len(self.replies()) > mark)
        return self.replies()[mark]

    def reboot(self):
        """Restart the node through /mtcl and reconnect once it has booted."""
        boots = self.boots()
        self.mtcl("REBOOT")
        self.wait_boot(boots)

    def wait_boot(self, boots):
        self.close()  # boot logs reach the console only while no client holds the API
        wait("next boot", lambda: self.boots() > boots, 600)
        self.connect()


@contextmanager
def bench(monkeypatch, tmp_path, case, companions=()):
    """Open a headless workbench with the Meshtacore node A placed: yields (workbench, node, results)."""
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
    monkeypatch.setenv("MB_COMPANIONS", ",".join(companions))
    monkeypatch.setenv(
        "MB_NO_BLUETOOTH", f"{symbol(elf, 'setBluetoothEnable(bool)'):#x}"
    )
    out = lab / "results" / case
    out.mkdir(parents=True, exist_ok=True)
    node = Node(port, cache / "nodefs/A/console.log")
    packets = (out / "packets.log").open("w")

    def on_packet(packet, interface):
        decoded = packet.get("decoded", {})
        routing = decoded.get("routing", {})
        detail = routing.get("errorReason") or decoded.get("text", "")
        print(
            f"{time.monotonic():.1f} {packet.get('from')} {decoded.get('portnum')} {detail!r}",
            file=packets,
            flush=True,
        )
        if decoded.get("portnum") == "TEXT_MESSAGE_APP":
            node.texts.append((packet["from"], decoded.get("text", "")))
        if routing:
            node.routing.append(
                (decoded.get("requestId"), packet.get("from"), detail or "NONE")
            )
            node.refused += detail == "RATE_LIMIT_EXCEEDED"

    pub.subscribe(on_packet, "meshtastic.receive")
    try:
        # A unix socket path is limited to about 100 bytes, so it cannot live under tmp_path.
        # trunk-ignore(bandit/B108)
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
                try:
                    yield wb, node, out
                finally:
                    wb.events.dump(str(out / "events.jsonl"))
    finally:
        pub.unsubscribe(on_packet, "meshtastic.receive")
        packets.close()
        node.close()
        if node.console.exists():
            shutil.copyfile(node.console, out / "console.log")


def start(wb, node):
    wb.sim.start(firmware_wait=timedelta(minutes=3))
    wait("first boot", lambda: node.boots() >= 1, 600)
    node.connect()
