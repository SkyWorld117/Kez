#!/usr/bin/env bash
set -Eeuo pipefail

# Helper script to generate a Tcl modulefile for a Kez environment.
# It iterates over isolated package directories and adds their bin,
# man pages, and pkg-config paths to the environment.

if [[ $# -lt 1 ]]; then
    printf "Usage: %s <environment_path>\n" "$0" >&2
    exit 1
fi

target_env=$(realpath "$1")
env_name=$(basename "$target_env")

tcl_quote() {
    local value=$1
    value=${value//\\/\\\\}; value=${value//\"/\\\"}
    value=${value//\$/\\\$}; value=${value//\[/\\[}; value=${value//\]/\\]}
    printf '"%s"' "$value"
}

printf '#%%Module1.0\n'
printf 'module-whatis "Loads the %s Kez environment"\n' "$env_name"
if [[ -f $target_env/.kez-runtime-identity ]]; then
    profile_system=
    while IFS='=' read -r key value; do
        if [[ $key == system ]]; then profile_system=$value; fi
    done < "$target_env/.kez-runtime-identity"
    # Paths in identity files are literal Tcl arguments, including dollar and
    # bracket characters. Existing module users need no initialized Kez shell.
    printf 'if {[module-info mode load]} {\n  if {[catch {exec '
    tcl_quote "$profile_system/bin/kez_runtime"
    printf ' check-profile '; tcl_quote "$target_env"
    printf ' --system '; tcl_quote "$profile_system"
    printf '} message]} {error $message}\n}\n'
fi

# We iterate over all package subdirectories in deterministic order. Hidden
# executor directories and the explicitly handled .venv are excluded.
while IFS= read -r -d '' pkg_dir; do
    # Add bin directory to PATH
    bin_dir="$pkg_dir/bin"
    if [[ -d "$bin_dir" ]]; then
        printf 'prepend-path PATH "%s"\n' "$bin_dir"
    fi

    # Add man pages to MANPATH
    man_dir="$pkg_dir/share/man"
    if [[ -d "$man_dir" ]]; then
        printf 'prepend-path MANPATH "%s"\n' "$man_dir"
    fi

    # Add pkg-config directories to PKG_CONFIG_PATH
    # Common paths for pkg-config are lib/pkgconfig, lib64/pkgconfig, and share/pkgconfig
    for pkgcfg_dir in "$pkg_dir/lib/pkgconfig" "$pkg_dir/lib64/pkgconfig" "$pkg_dir/share/pkgconfig"; do
        if [[ -d "$pkgcfg_dir" ]]; then
            printf 'prepend-path PKG_CONFIG_PATH "%s"\n' "$pkgcfg_dir"
        fi
    done
done < <(find "$target_env" -maxdepth 1 -type d ! -name ".*" -print0 | sort -z)

# Ask the ordinary activation path for native driver bindings in a subshell.
if [[ -n ${KEZ_HOME:-} && -n ${KEZ_WORKDIR:-} && -x $KEZ_HOME/bin/kez ]]; then
    binding_kind=
    binding_paths=$(yq -r '.paths | [.compilers, .mpis, .vendors] | .[]' "$KEZ_HOME/manifest.yaml")
    mapfile -t binding_roots <<< "$binding_paths"
    binding_kinds=(compiler mpi vendor)
    for index in "${!binding_roots[@]}"; do
        binding_root=${binding_roots[$index]}
        [[ $binding_root == /* ]] || binding_root="$KEZ_WORKDIR/$binding_root"
        binding_root=$(realpath -m -- "$binding_root")
        if [[ ${target_env%/*} == "$binding_root" ]]; then
            binding_kind=${binding_kinds[$index]}
            break
        fi
    done
    if [[ $binding_kind == vendor ]]; then
        if [[ -n $(find "$target_env" -maxdepth 6 \
            \( -path '*/bin/nvc' -o -path '*/bin/icx' \) -executable -print -quit) ]]; then binding_kind=compiler; fi
    fi
    if [[ -n $binding_kind ]]; then
        (
            unset KEZ_COMPILER KEZ_VENDOR KEZ_MPI
            binding_commands=$("$KEZ_HOME/bin/kez" "$binding_kind" load "$env_name")
            eval "$binding_commands"
            if [[ $binding_kind == compiler ]]; then
                binding_keys=$KEZ_COMPILER_SAVED_KEYS
            elif [[ $binding_kind == mpi ]]; then
                binding_keys=$KEZ_MPI_SAVED_KEYS
            else
                binding_keys="$KEZ_VENDOR_SAVED_KEYS KEZ_SYSTEM"
                printf 'prepend-path CMAKE_PREFIX_PATH '; tcl_quote "$target_env"; printf '\n'
            fi
            for binding in $binding_keys; do
                if [[ -n ${!binding:-} ]]; then
                    printf 'setenv %s ' "$binding"; tcl_quote "${!binding}"; printf '\n'
                else
                    printf 'unsetenv %s\n' "$binding"
                fi
            done
            if [[ $binding_kind == compiler ]]; then binding_bin=${CC%/*}
            elif [[ $binding_kind == mpi ]]; then binding_bin=${MPICC%/*}
            else binding_bin=$target_env/bin; fi
            printf 'prepend-path PATH '; tcl_quote "$binding_bin"; printf '\n'
            if [[ $binding_kind == compiler ]]; then
                printf 'if {[info exists env(KEZ_VENDOR_PREFIX)] && [file executable [file join $env(KEZ_VENDOR_PREFIX) bin nvcc]]} {prepend-path PATH [file join $env(KEZ_VENDOR_PREFIX) bin]}\n'
            fi
            printf 'prepend-path CMAKE_PREFIX_PATH '; tcl_quote "$KEZ_SYSTEM"; printf '\n'
            for pkgcfg_dir in "$KEZ_SYSTEM/lib/pkgconfig" "$KEZ_SYSTEM/lib64/pkgconfig" "$KEZ_SYSTEM/share/pkgconfig"; do
                printf 'prepend-path PKG_CONFIG_PATH '; tcl_quote "$pkgcfg_dir"; printf '\n'
            done
        )
    fi
fi

# Emit the venv last: modulecmd applies each prepend-path in sequence, so this
# leaves the venv interpreter ahead of package-provided executables.
if [[ -d $target_env/.venv/bin ]]; then
    printf 'setenv VIRTUAL_ENV "%s"\n' "$target_env/.venv"
    printf 'prepend-path PATH "%s"\n' "$target_env/.venv/bin"
fi
