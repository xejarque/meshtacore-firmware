#!/bin/bash
# Fill an isolated MeshBench lab. Never edits an installed application.
set -euo pipefail
mkdir -p "${1:?pass a scratch directory}"
cd "$1"
fetch() {
	local file=$1 digest=$2 url=$3
	if [[ ! -f $file ]]; then
		curl -fsSL "$url" -o "$file.part"
		mv "$file.part" "$file"
	fi
	echo "$digest  $file" | shasum -a 256 -c -
}
fetch sd.zip 6c82006927dfe8bf29e2b3ba19d23fe6e2a4fc70f0d9055101789d78756c425c \
	https://nsscprodmedia.blob.core.windows.net/prod/software-and-other-downloads/softdevices/s140/s140nrf52611.zip
mkdir -p s140-6.1.1
unzip -jo sd.zip '*.hex' '*.txt' -d s140-6.1.1
host=$(uname -sm)
if [[ ${host} != "Darwin arm64" ]]; then
	echo "Only macOS arm64 is set up so far" >&2
	exit 1
fi
fetch mb.dmg e772c2832ab2bce72f1c59fe6e4713e1f8fb55142129b397b6a67502f744122a \
	https://github.com/MeshBench/meshbench/releases/download/v0.5.0/MeshBench-arm64-bundled.dmg
mount=$(mktemp -d)
hdiutil attach -quiet -readonly -nobrowse -mountpoint "$mount" mb.dmg
trap 'hdiutil detach -quiet "$mount"' EXIT
ditto "$mount/MeshBench.app" MeshBench.app
# Official MeshCore peers for the interoperability cases.
fetch official.uf2 cf3fafb6863e46b23b06eb2a37164903a1f9ae9b9dff008bf7e91d66f7026fe3 \
	https://github.com/meshcore-dev/MeshCore/releases/download/repeater-v1.14.1/RAK_4631_repeater-v1.14.1-467959c.uf2
fetch peer.uf2 bf5805dcd110494be295e88e3163104d802261455cdc882d3c586fad85ad49c8 \
	https://github.com/meshcore-dev/MeshCore/releases/download/companion-v1.19.0/RAK_4631_companion_radio_usb-v1.19.0-a292187.uf2
