#!/usr/bin/env bash
# Runs inside the native test container: refresh the cached tree from /src, then hand over to
# bin/run-tests.sh. The tree and PlatformIO's packages live in a volume that bin/test-native-docker.sh
# mounts on /firmware, so a run only compiles what changed since the last one.
set -euo pipefail

readonly SOURCE=/src
readonly CACHE=/firmware
readonly TREE=$CACHE/tree

# Two runs on one tree would overwrite each other's objects. Held until the container exits.
exec 8>"$CACHE/lock"
if ! flock -n 8; then
	echo "RESULT: BUSY another run is using this checkout's test cache - wait for it to finish"
	exit 4
fi

# Everything but .pio is replaced, so a file deleted or renamed in the checkout goes too. tar keeps
# mtimes, which is what lets PlatformIO skip the unchanged ones. .git stays out: APP_VERSION carries
# the commit hash, so it would recompile every source after each commit.
mkdir -p "$TREE"
find "$TREE" -mindepth 1 -maxdepth 1 ! -name .pio -exec rm -rf {} +
tar -C "$SOURCE" --exclude=./.pio --exclude=./.git -cf - . | tar -C "$TREE" -xf -
cd "$TREE"

# Left by the previous run: gcov would merge its counters into this one and complain about rebuilt
# objects, and the run record of a killed container reads as a run in progress, pids being reused.
if [[ -d .pio ]]; then
	find .pio -name '*.gcda' -delete
	rm -f .pio/runtests/current.tsv
fi

# Disable BUILD_EPOCH to avoid full rebuilds between test runs (matches CI)
# shellcheck disable=SC2016 # $UNIX_TIME is literal text in platformio.ini.
sed -i 's/-DBUILD_EPOCH=$UNIX_TIME/#-DBUILD_EPOCH=$UNIX_TIME/' platformio.ini

exec ./bin/run-tests.sh "$@"
