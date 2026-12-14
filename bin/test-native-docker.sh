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
# Each checkout keeps its build in a Docker volume, so only the first run compiles everything. A run
# also removes the volumes of checkouts that no longer exist, such as deleted worktrees.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
IMAGE_NAME="meshtastic-native-test"
# One volume per checkout: worktrees building into the same one would recompile each other away.
CACHE_VOLUME="meshtastic-native-cache-$(printf '%s' "$ROOT_DIR" | cksum | cut -d' ' -f1)"
# Holds the checkout path, which the name only hashes: it is how an orphaned volume is recognised.
CACHE_LABEL="meshtacore.checkout"

# git has no hook for a removed worktree, so whoever runs next collects what it left behind.
prune_orphaned_caches() {
	local volume checkout
	docker volume ls --filter "label=$CACHE_LABEL" --format "{{.Name}}"$'\t'"{{.Label \"$CACHE_LABEL\"}}" |
		while IFS=$'\t' read -r volume checkout; do
			if [[ ! -d $checkout ]] && docker volume rm "$volume" >/dev/null; then
				echo "Removed the test cache of the deleted checkout $checkout" >&2
			fi
		done
}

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

prune_orphaned_caches

if $CLEAN; then
	docker volume rm --force "$CACHE_VOLUME" >/dev/null
fi
# Created here rather than by docker run, which cannot label it.
docker volume create --label "$CACHE_LABEL=$ROOT_DIR" "$CACHE_VOLUME" >/dev/null

# Extra args (e.g. -f test_transmit_history, --quiet) pass through to run-tests.sh.
exec docker run --rm \
	-v "$ROOT_DIR:/src:ro" \
	-v "$CACHE_VOLUME:/firmware" \
	-e PLATFORMIO_CORE_DIR=/firmware/platformio \
	"$IMAGE_NAME" \
	bash /src/bin/lib/native-docker-entry.sh ${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"}
