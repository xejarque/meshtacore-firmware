# Meshtacore on MeshBench

Runs a real `rak4631` image in Renode with a virtual SX1262, so a check needs no board. The harness comes from
ZephtaCore's `tests/meshbench`. macOS arm64 only so far.

```bash
export MB_LAB=$HOME/.cache/mt-meshbench   # not /tmp: macOS empties it and the downloads are lost
python3.12 -m venv "$MB_LAB/venv" && source "$MB_LAB/venv/bin/activate"
python -m pip install -r tests/meshbench/requirements.txt
bash tests/meshbench/prepare.sh "$MB_LAB"
pio run -e rak4631
export MB_UF2=$(ls "$PWD"/.pio/build/rak4631/*.uf2) MB_ELF=$(ls "$PWD"/.pio/build/rak4631/*.elf)
python -m pytest -v tests/meshbench
```

The three cases take about 13 minutes: a node needs some 2 minutes to boot and 3 to reboot, because the emulator
runs slower than real time. That also makes the phone API refuse texts sent close together (the harness resends
them), and the release image logs only warnings and errors, so boots are counted by one of those.

Not covered: BLE, the bootloader, LR11x0 radios, real RF, and channel keys of 16 bytes or less (the emulator
cannot run the CryptoCell).
