#!/usr/bin/env bash

# Store complete source snapshots atomically and discard unusable cache entries.
set -Eeuo pipefail

: "${KEZ_HOME:=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)}"
source "$KEZ_HOME/scripts/colored_io.sh"

if [[ $# != 2 && $# != 3 ]] || [[ $1 != store && $1 != restore ]]; then
    error "Usage: source_cache.sh <store|restore> CACHE [file|directory]"
    exit 2
fi
mode=$1
cache=$2
kind=${3:-directory}
if [[ $kind != file && $kind != directory ]]; then
    error "Invalid source cache payload type: $kind"
    exit 2
fi
mkdir -p -- "$(dirname -- "$cache")"
cache=$(realpath -m -- "$cache")
if [[ -e $cache && ! -f $cache ]]; then
    error "Source cache path is not a regular file: $cache"
    exit 2
fi
exec {cache_lock}> "$cache.lock"
flock "$cache_lock"
temporary=
cleanup() {
    if [[ -n $temporary ]]; then rm -rf -- "$temporary"; fi
}
trap cleanup EXIT

if [[ $mode == store ]]; then
    temporary=$(mktemp "${cache}.tmp.XXXXXX")
    tar -czf "$temporary" --format=posix source
    gzip -t -- "$temporary"
    mv -f -- "$temporary" "$cache"
    temporary=
else
    [[ -f $cache ]] || exit 1
    temporary=$(mktemp -d .kez-source.XXXXXX)
    if gzip -t -- "$cache" && tar -xzf "$cache" -C "$temporary" &&
        { [[ $kind == file && -f $temporary/source ]] ||
          [[ $kind == directory && -d $temporary/source ]]; }; then
        mv -- "$temporary/source" source
    else
        warning "Discarding invalid cached source: $cache"
        rm -f -- "$cache"
        exit 1
    fi
fi
