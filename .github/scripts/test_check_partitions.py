"""
check_partitions.py decides whether a pull request may change where an ESP32 keeps its configuration. These cases pin
that a moved or resized partition and a swapped table are reported, that spelling differences are not, and that the
check fails instead of passing when it has nothing to compare.
"""

import json
import pathlib
import tempfile
import unittest

import check_partitions as cp

TABLE = """# Name, Type, SubType, Offset, Size, Flags
nvs,    data, nvs,    0x009000, 0x005000,
app,    app,  ota_0,  0x010000, 0x250000,
spiffs, data, spiffs, 0x300000, 0x100000,
"""


class Fixture(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = pathlib.Path(temp.name)

    def write(self, path, text):
        target = self.root / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(text)
        return target

    def tables(self, head_table=TABLE, head_name="table.csv", env="board"):
        for side, table, name in (
            ("base", TABLE, "table.csv"),
            ("head", head_table, head_name),
        ):
            self.write(f"{side}/table.csv", table)
            config = [
                [
                    "env:board" if side == "base" else f"env:{env}",
                    [[cp.PARTITIONS, name]],
                ]
            ]
            self.write(f"{side}.json", json.dumps(config))
        return cp.compare_tables(
            self.root / "base",
            self.root / "base.json",
            self.root / "head",
            self.root / "head.json",
        )

    def manifest(self, side, offset):
        part = {"name": "spiffs", "type": "data", "subtype": "spiffs"}
        part |= {"offset": offset, "size": "0x100000"}
        manifest = {"platformioTarget": "board", "part": [part]}
        self.write(f"{side}/firmware-board.mt.json", json.dumps(manifest))


class Tables(Fixture):
    def test_same_table_passes(self):
        self.assertEqual(self.tables(), {})

    def test_other_spelling_of_the_same_layout_passes(self):
        respelled = TABLE.replace("0x100000", "1M").replace("0x009000", "0x9000")
        self.assertEqual(self.tables(respelled), {})

    def test_moved_partition_is_reported(self):
        self.assertIn("board", self.tables(TABLE.replace("0x300000", "0x310000")))

    def test_resized_partition_is_reported(self):
        self.assertIn("board", self.tables(TABLE.replace("0x250000", "0x260000")))

    def test_swapped_framework_table_is_reported(self):
        self.assertIn("board", self.tables(head_name="default_8MB.csv"))

    def test_table_added_over_the_board_default_is_reported(self):
        self.tables()
        base = [["env:board", [[cp.PARTITIONS, "table.csv"]]], ["env:plain", []]]
        head = [base[0], ["env:plain", [[cp.PARTITIONS, "table.csv"]]]]
        self.write("base.json", json.dumps(base))
        self.write("head.json", json.dumps(head))
        changed = cp.compare_tables(
            self.root / "base",
            self.root / "base.json",
            self.root / "head",
            self.root / "head.json",
        )
        self.assertEqual(list(changed), ["plain"])

    def test_nothing_in_common_fails(self):
        self.assertIn("", self.tables(env="renamed"))


class Manifests(Fixture):
    def compare(self, built_offset):
        self.manifest("release", "0x670000")
        self.manifest("built", built_offset)
        return cp.compare_manifests(self.root / "release", self.root / "built")

    def test_same_resolved_table_passes(self):
        self.assertEqual(self.compare("0x670000"), {})

    def test_moved_resolved_partition_is_reported(self):
        self.assertIn("board", self.compare("0x680000"))

    def test_missing_release_manifests_fail(self):
        self.manifest("built", "0x670000")
        self.assertIn(
            "", cp.compare_manifests(self.root / "release", self.root / "built")
        )

    def test_listed_env_is_allowed(self):
        self.manifest("release", "0x670000")
        self.manifest("built", "0x680000")
        allow = self.write("allow.txt", "# deliberate\nboard  # moved for 8 MB\n")
        argv = ["manifests", str(self.root / "release"), str(self.root / "built")]
        self.assertEqual(cp.main(argv), 1)
        self.assertEqual(cp.main(argv + ["--allow", str(allow)]), 0)


if __name__ == "__main__":
    unittest.main()
