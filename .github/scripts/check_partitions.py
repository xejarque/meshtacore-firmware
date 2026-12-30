#!/usr/bin/env python3
"""Fail when an ESP32 partition table differs from the one of the last release.

A node updated over the air or by USB keeps its flash contents, so a table that moves or resizes a partition loses
the stored configuration.

    check_partitions.py tables BASE_ROOT BASE_CONFIG HEAD_ROOT HEAD_CONFIG [--allow FILE]
    check_partitions.py manifests RELEASE_DIR BUILT_DIR [--allow FILE]

CONFIG is the output of "pio project config --json-output". "tables" covers every board, comparing the CSV files of
the repository (framework tables by name). "manifests" compares the resolved tables of the boards just built.
"""

import argparse
import json
import pathlib
import sys

PARTITIONS = "board_build.partitions"


def number(text):
    """Parse a partition offset or size: decimal, hex, or with a K or M suffix. Empty means automatic."""
    text = str(text).strip()
    if not text:
        return None
    scale = {"K": 1024, "M": 1024 * 1024}.get(text[-1].upper())
    return int(text[:-1], 0) * scale if scale else int(text, 0)


def row(name, kind, subtype, offset, size):
    return (name, kind, subtype, number(offset), number(size))


def csv_layout(path):
    rows = []
    for line in path.read_text().splitlines():
        line = line.split("#", 1)[0].strip()
        if line:
            fields = [field.strip() for field in line.split(",")]
            rows.append(row(*fields[:5]))
    return rows


def layout(root, table):
    """Return the rows of a table kept in the repository, or its name for one that ships with the framework."""
    path = pathlib.Path(root) / table
    return csv_layout(path) if path.is_file() else table


def env_tables(config_file):
    """Return {env: partition table} of every env in a "pio project config" dump."""
    envs = {}
    for section, options in json.loads(pathlib.Path(config_file).read_text()):
        if section.startswith("env:"):
            envs[section[4:]] = dict(options).get(PARTITIONS)
    return envs


def compare_tables(base_root, base_config, head_root, head_config):
    base, head = env_tables(base_config), env_tables(head_config)
    checked = [env for env in base if env in head and base[env]]
    if not checked:
        return {"": "no env with a partition table was found: nothing was checked"}
    changed = {}
    for env in checked:
        old, new = base[env], head[env]
        if not new or layout(base_root, old) != layout(head_root, new):
            changed[env] = f"{old} -> {new}"
    for env in base:
        # Leaving the board's default table moves partitions too
        if env in head and not base[env] and head[env]:
            changed[env] = f"board default -> {head[env]}"
    return changed


def manifest_tables(directory):
    """Return {env: rows} of every .mt.json under directory that carries a partition table."""
    tables = {}
    for path in pathlib.Path(directory).rglob("*.mt.json"):
        manifest = json.loads(path.read_text())
        if manifest.get("part"):
            tables[manifest["platformioTarget"]] = [
                row(p["name"], p["type"], p["subtype"], p["offset"], p["size"])
                for p in manifest["part"]
            ]
    return tables


def compare_manifests(release_dir, built_dir):
    release, built = manifest_tables(release_dir), manifest_tables(built_dir)
    if not release or not built:
        return {"": "no partition table to compare: nothing was checked"}
    return {
        env: "differs from the release manifest"
        for env, rows in built.items()
        if env in release and release[env] != rows
    }


def allowed(path):
    """Return the envs whose table change is deliberate: one per line, "#" starts a comment."""
    if not path or not pathlib.Path(path).is_file():
        return set()
    lines = pathlib.Path(path).read_text().splitlines()
    return {line.split("#", 1)[0].strip() for line in lines} - {""}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    modes = parser.add_subparsers(dest="mode", required=True)
    tables = modes.add_parser("tables")
    for name in ("base_root", "base_config", "head_root", "head_config"):
        tables.add_argument(name)
    manifests = modes.add_parser("manifests")
    manifests.add_argument("release_dir")
    manifests.add_argument("built_dir")
    for mode in (tables, manifests):
        mode.add_argument("--allow", help="file listing envs with a deliberate change")
    args = parser.parse_args(argv)

    if args.mode == "tables":
        changed = compare_tables(
            args.base_root, args.base_config, args.head_root, args.head_config
        )
    else:
        changed = compare_manifests(args.release_dir, args.built_dir)
    for env in allowed(args.allow):
        changed.pop(env, None)

    if not changed:
        print("Partition tables match the last release")
        return 0
    for env, detail in sorted(changed.items()):
        print(f"::error::{env or 'partitions'}: {detail}")
    print(
        "A changed partition table loses the configuration of updated nodes. "
        "If it is deliberate, list the env in .github/partition_changes.txt and say so in the release notes."
    )
    return 1


if __name__ == "__main__":
    sys.exit(main())
