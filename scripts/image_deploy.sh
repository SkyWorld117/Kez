#!/usr/bin/env bash

# Deploy using host utilities and the image itself, before the Kez binary exists.
set -Eeuo pipefail
export LC_ALL=C
source "$(dirname "${BASH_SOURCE[0]}")/colored_io.sh"

fail() { error "$*"; exit 1; }
if [[ ${1:-} == --help || ${1:-} == -h ]]; then
    printf '%s\n' 'Usage: kez image build --output FILE' '       kez image deploy FILE'
    exit 0
fi
[[ $# == 1 && -n $1 && $1 != -* ]] || fail "Usage: kez image deploy FILE"
image_file=$1

[[ -n ${KEZ_HOME:-} && -f $KEZ_HOME/manifest.yaml && -f $KEZ_HOME/Makefile ]] ||
    fail "KEZ_HOME must point to a Kez checkout; source setup-env.sh first"
[[ ${KEZ_WORKDIR:-} == /* && $KEZ_WORKDIR != / ]] ||
    fail "KEZ_WORKDIR must be an absolute work-directory path; source setup-env.sh first"
[[ -f $KEZ_WORKDIR/config.yaml ]] || fail "Missing $KEZ_WORKDIR/config.yaml; source setup-env.sh first"
command -v yq >/dev/null || fail "yq is required; source setup-env.sh first"
for tool in realpath sha256sum; do
    command -v "$tool" >/dev/null || fail "Required image tool is missing: $tool"
done

work=$(realpath -m -- "$KEZ_WORKDIR")
system_path=$(yq -er '.paths.system' "$KEZ_HOME/manifest.yaml")
[[ -n $system_path && $system_path != /* ]] || fail "manifest.yaml paths.system must be relative to KEZ_WORKDIR"
system=$(realpath -m -- "$work/$system_path")
[[ $system == "$work/"* ]] || fail "The system directory must be inside KEZ_WORKDIR"
if [[ -n ${KEZ_SYSTEM:-} && $(realpath -m -- "$KEZ_SYSTEM") != "$system" ]]; then
    fail "KEZ_SYSTEM does not match the configured system directory; source setup-env.sh again"
fi

[[ ${KEZ_NPROC:-} =~ ^[1-9][0-9]*$ ]] || fail "KEZ_NPROC must be a positive integer; source setup-env.sh first"
[[ -r $image_file && -f $image_file ]] || fail "Cannot read image: $image_file"
image_file=$(realpath -- "$image_file")
[[ ! -e $system || -d $system ]] || fail "System destination is not a directory: $system"
[[ ! -d $system || -z $(ls -A -- "$system") ]] || fail "System destination must be empty: $system"
[[ $system != *[!\ -~]* && ! $system =~ [[:space:]:] ]] ||
    fail "System destination must be an ASCII path without whitespace or colons"
LC_ALL=C awk 'NR > 100 { exit 1 } /^__KEZ_SYSTEM_ARCHIVE__$/ { found=1; exit } END { if (!found) exit 1 }' \
    "$image_file" || fail "Not a Kez system image: $image_file"
if [[ -f $image_file.sha256 ]]; then
    read -r expected _ < "$image_file.sha256" || fail "Cannot read image checksum"
    expected=${expected#\\}
    [[ $expected =~ ^[[:xdigit:]]{64}$ ]] || fail "Invalid image checksum: $image_file.sha256"
    digest=$(sha256sum < "$image_file")
    [[ ${digest%% *} == "${expected,,}" ]] || fail "Image checksum mismatch: $image_file"
    success "Image checksum verified"
fi
bash "$image_file" "$system"
# Rebuild all backend objects so a reused checkout cannot retain old paths.
PATH="$system/bin:$PATH" make -B -C "$KEZ_HOME" -j"$KEZ_NPROC" \
    KEZ_SYSTEM="$system" CXX="$system/bin/g++"
success "System image deployed at $system"
