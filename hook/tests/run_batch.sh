#!/bin/sh
# Invoked by make -C hook test-batch. Only the compiled probe runs in the hook.
set -eu
probe=$1 lib=$2 bin=$3
root=$(mktemp -d /tmp/ovnfs-batch.XXXXXX)
pid=
cleanup() {
    if [ -n "$pid" ]; then kill "$pid" 2>/dev/null || :; wait "$pid" || :; fi
    rm -rf "$root"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
export HOME="$root/home"
mkdir "$HOME" "$root/src"
unset OVNFS_HOOK_MOUNT OVNFS_HOOK_CWD OVNFS_HOOK_FDS OVNFS_HOOK_INHERIT
"$probe" inactive
cli() { "$bin" --state "$root/s" --mount "$root/m" "$@"; }
"$bin" --state "$root/s" --mount "$root/m" serve --proto hook --no-guard --hook-server --idle-exit 0 >"$root/log" 2>&1 &
pid=$!
i=0
while [ ! -S "$root/s/hook.sock" ]; do
    i=$((i + 1))
    if [ "$i" -gt 100 ] || ! kill -0 "$pid" 2>/dev/null; then cat "$root/log" >&2; exit 1; fi
    sleep .05
done
cli new --name batch "$root/src" >/dev/null
cli hook --lib "$lib" --checkout batch -- "$probe"
