#!/usr/bin/env bash
# Run native PlatformIO tests inside Docker (for macOS / non-Linux hosts) through bin/run-tests.sh,
# so the verdict is its RESULT line and exit code, not pio's.
#
# Usage:
#   ./bin/test-native-docker.sh                          # run all native tests
#   ./bin/test-native-docker.sh -f test_transmit_history  # run specific test filter (FILTERED, not GREEN)
#   ./bin/test-native-docker.sh --quiet                   # print only the RESULT line
#   ./bin/test-native-docker.sh --clean                   # drop this checkout's build cache first
#   ./bin/test-native-docker.sh --rebuild                 # force rebuild the image (implies --clean)
#
# Each checkout keeps its build in a Docker volume, so only the first run compiles everything.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
IMAGE_NAME="meshtastic-native-test"
# One volume per checkout: worktrees building into the same one would recompile each other away.
CACHE_VOLUME="meshtastic-native-cache-$(printf '%s' "$ROOT_DIR" | cksum | cut -d' ' -f1)"

REBUILD=false
CLEAN=false
EXTRA_ARGS=()

for arg in "$@"; do
	if [[ "$arg" == "--rebuild" ]]; then
		REBUILD=true
		CLEAN=true
	elif [[ "$arg" == "--clean" ]]; then
		CLEAN=true
	else
		EXTRA_ARGS+=("$arg")
	fi
done

if $REBUILD || ! docker image inspect "$IMAGE_NAME" >/dev/null 2>&1; then
	echo "Building test image (first run may take a few minutes)..." >&2
	docker build -t "$IMAGE_NAME" -f "$ROOT_DIR/Dockerfile.test" "$ROOT_DIR" >&2
fi

if $CLEAN; then
	docker volume rm --force "$CACHE_VOLUME" >/dev/null
fi

# Extra args (e.g. -f test_transmit_history, --quiet) pass through to run-tests.sh.
exec docker run --rm \
	-v "$ROOT_DIR:/src:ro" \
	-v "$CACHE_VOLUME:/firmware" \
	-e PLATFORMIO_CORE_DIR=/firmware/platformio \
	"$IMAGE_NAME" \
	bash /src/bin/lib/native-docker-entry.sh ${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"}
