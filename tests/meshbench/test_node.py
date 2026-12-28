"""Opt-in: one Meshtacore RAK4631 image booted under MeshBench, driven through its API."""

import time

import pytest
from lab import bench, needs_lab, start

pytestmark = needs_lab


@pytest.fixture
def node(monkeypatch, tmp_path):
    with bench(monkeypatch, tmp_path, "node") as (wb, meshtacore, _):
        start(wb, meshtacore)
        yield meshtacore


def test_command_is_answered(node):
    assert "MESHTACORE" in node.mtcl("VERSION")


def test_hop_mask_survives_a_reboot(node):
    node.mtcl("HOPMASK 5 3")
    assert "saved and verified" in node.mtcl("SAVE")
    node.reboot()
    assert "S:5, L:3" in node.mtcl("HOPMASK")


def test_admin_key_survives_a_reboot(node):
    key = bytes(range(32, 64))  # any 32 bytes: only its persistence is checked
    local = node.client.localNode
    local.localConfig.security.admin_key.append(key)
    local.writeConfig("security")
    time.sleep(10)  # let the node store it before the restart
    node.reboot()
    assert key in node.client.localNode.localConfig.security.admin_key
