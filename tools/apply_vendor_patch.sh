#!/usr/bin/env bash

# Vendor script installers create their patchable headers in the installed
# tree. Reused vendor dependencies may already carry the exact same patch.
set -Eeuo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/../scripts/colored_io.sh"
if [[ $# -lt 2 || $# -gt 3 || ! -d $1 || ! -f $2 ||
      ( $# == 3 && $3 != --reverse ) ]]; then
    error "Usage: apply_vendor_patch.sh <installed-prefix> <patch-file> [--reverse]"
    exit 2
fi
direction=--forward
opposite=--reverse
state='already applied'
if [[ ${3:-} == --reverse ]]; then
    direction=--reverse
    opposite=--forward
    state='already disabled'
fi
cd "$1"
# --force prevents GNU patch from silently switching direction when -R was
# requested for an original file. Both probes must use exactly their direction.
if patch --batch --force "$direction" --dry-run -p1 --input="$2" >/dev/null 2>&1; then
    patch --batch --force "$direction" -p1 --input="$2"
elif patch --batch --force "$opposite" --dry-run -p1 --input="$2" >/dev/null 2>&1; then
    info "Vendor patch is ${state}: $(basename "$2")"
else
    error "Vendor patch does not match the installed files: $2"
    exit 1
fi
