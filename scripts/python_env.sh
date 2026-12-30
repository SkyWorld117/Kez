#!/usr/bin/env bash

# Reconcile one shared Python virtual environment with the exact requirements
# represented by Python-toolchain package nodes. Requirements are always
# compiled and synchronized together into a fresh venv, so uv performs one
# deterministic transaction and never races with another package worker.

set -Eeuo pipefail

: "${KEZ_HOME:=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)}"
source "${KEZ_HOME}/scripts/colored_io.sh"

stage_dir=
venv_backup=
state_backup=
target_env=

cleanup() {
    local status=$?
    if (( status != 0 )) && [[ -n $target_env ]]; then
        if [[ -n $venv_backup && -d $venv_backup ]]; then
            rm -rf -- "$target_env/.venv"
            mv -- "$venv_backup" "$target_env/.venv"
        fi
        if [[ -n $state_backup && -d $state_backup ]]; then
            rm -rf -- "$target_env/.kez-python"
            mv -- "$state_backup" "$target_env/.kez-python"
        fi
    fi
    if [[ -n $stage_dir && -d $stage_dir ]]; then
        rm -rf -- "$stage_dir"
    fi
    if [[ -n $venv_backup && -d $venv_backup ]]; then
        rm -rf -- "$venv_backup"
    fi
    if [[ -n $state_backup && -d $state_backup ]]; then
        rm -rf -- "$state_backup"
    fi
    return "$status"
}
trap cleanup EXIT

usage() {
    error "Usage: python_env.sh <sync-plan ENV PLAN_RUNTIME|remove-package ENV PACKAGE|register-package ENV PACKAGE>"
    exit 2
}

validate_package_name() {
    if [[ ! $1 =~ ^[A-Za-z0-9][A-Za-z0-9_.+-]*$ ]]; then
        error "Invalid package name in Python environment state: $1"
        exit 2
    fi
}

prepare_stage() {
    target_env=$1
    if [[ -z $target_env || $target_env == / ]]; then
        error "Invalid target environment for Python environment synchronization"
        exit 2
    fi
    mkdir -p -- "$target_env/.tmp"
    stage_dir=$(mktemp -d "$target_env/.tmp/.kez-python-state.XXXXXX")
    mkdir -p -- "$stage_dir/packages"
    if [[ -d $target_env/.kez-python/packages ]]; then
        cp -a -- "$target_env/.kez-python/packages/." "$stage_dir/packages/"
    fi
}

apply_plan_declarations() {
    local plan_runtime=$1
    local package_dir package requirement_file
    if [[ ! -d $plan_runtime ]]; then
        error "Python environment plan runtime does not exist: $plan_runtime"
        exit 2
    fi

    for package_dir in "$plan_runtime"/*; do
        [[ -f $package_dir/package-name ]] || continue
        IFS= read -r package < "$package_dir/package-name"
        if [[ $package == .kez-python-environment ]]; then
            continue
        fi
        validate_package_name "$package"
        rm -f -- "$stage_dir/packages/$package.requirements"

        # Installing Python itself creates an environment even if no package
        # has declared a PyPI requirement yet.
        if [[ -f $package_dir/provides-python-environment ||
            -f $package_dir/uses-python-environment ]]; then
            requirement_file="$package_dir/python-requirements"
            if [[ -f $requirement_file ]]; then
                cp -- "$requirement_file" "$stage_dir/packages/$package.requirements"
            else
                : > "$stage_dir/packages/$package.requirements"
            fi
        fi
    done
}

remove_package_declaration() {
    local package=$1
    validate_package_name "$package"
    rm -f -- "$stage_dir/packages/$package.requirements"
}

virtual_environment_site_packages() {
    local -a candidates=()
    shopt -s nullglob
    candidates=("$target_env/.venv/lib/"python*/site-packages)
    shopt -u nullglob
    if (( ${#candidates[@]} != 0 )); then
        printf '%s\n' "${candidates[0]}"
    fi
}

register_package_paths() {
    local package=$1
    local site_packages path_file path
    local -a paths=()
    validate_package_name "$package"
    [[ $package != python ]] || return 0
    site_packages=$(virtual_environment_site_packages)
    [[ -n $site_packages ]] || return 0

    path_file="$site_packages/kez-$package.pth"
    shopt -s nullglob
    paths=("$target_env/$package/lib/"python*/site-packages
           "$target_env/$package/lib64/"python*/site-packages)
    shopt -u nullglob
    rm -f -- "$path_file"
    for path in "${paths[@]}"; do
        [[ -d $path ]] || continue
        printf '%s\n' "$path" >> "$path_file"
    done
}

refresh_package_paths() {
    local site_packages package_dir package path_file
    local -a managed_paths=()
    site_packages=$(virtual_environment_site_packages)
    [[ -n $site_packages ]] || return 0

    shopt -s nullglob
    managed_paths=("$site_packages/"kez-*.pth)
    shopt -u nullglob
    for path_file in "${managed_paths[@]}"; do
        rm -f -- "$path_file"
    done
    for package_dir in "$target_env"/*; do
        [[ -d $package_dir ]] || continue
        package=$(basename -- "$package_dir")
        [[ $package =~ ^[A-Za-z0-9][A-Za-z0-9_.+-]*$ ]] || continue
        register_package_paths "$package"
    done
}

write_combined_requirements() {
    local file
    local -a package_files=()
    shopt -s nullglob
    package_files=("$stage_dir/packages/"*.requirements)
    shopt -u nullglob
    if (( ${#package_files[@]} == 0 )); then
        return 1
    fi

    : > "$stage_dir/requirements.txt"
    for file in "${package_files[@]}"; do
        while IFS= read -r requirement || [[ -n $requirement ]]; do
            [[ -n $requirement ]] || continue
            printf '%s\n' "$requirement" >> "$stage_dir/requirements.txt"
        done < "$file"
    done
    LC_ALL=C sort -u -o "$stage_dir/requirements.txt" "$stage_dir/requirements.txt"
    return 0
}

python_signature() {
    local python=$1
    env -u PYTHONHOME -u PYTHONPATH PYTHONNOUSERSITE=1 "$python" -c \
        'import sys; print(sys.version.split()[0] + " " + (sys.implementation.cache_tag or ""))'
}

uv_executable() {
    if [[ -n ${KEZ_UV:-} ]]; then
        if [[ ! -x $KEZ_UV ]]; then
            error "Configured uv executable is not available: $KEZ_UV"
            return 1
        fi
        printf '%s\n' "$KEZ_UV"
        return
    fi

    if ! command -v uv >/dev/null 2>&1; then
        error "uv is missing from the Kez system environment"
        return 1
    fi
    command -v uv
}

replace_state() {
    if [[ -d $target_env/.kez-python ]]; then
        state_backup="$target_env/.tmp/.kez-python-backup.$$"
        rm -rf -- "$state_backup"
        mv -- "$target_env/.kez-python" "$state_backup"
    fi
    mv -- "$stage_dir" "$target_env/.kez-python"
    stage_dir=
    if [[ -n $state_backup && -d $state_backup ]]; then
        rm -rf -- "$state_backup"
    fi
    state_backup=
}

remove_python_environment() {
    rm -rf -- "$target_env/.venv" "$target_env/.kez-python"
    info "Removed unused Python virtual environment from $target_env"
}

rebuild_virtual_environment() {
    local base_python=$1
    local uv=$2
    local uv_cache="$target_env/.tmp/uv-cache"

    mkdir -p -- "$uv_cache"
    if [[ -s $stage_dir/requirements.txt ]]; then
        env -u CONDA_PREFIX -u PYTHONHOME -u PYTHONPATH -u VIRTUAL_ENV PYTHONNOUSERSITE=1 \
            UV_CACHE_DIR="$uv_cache" "$uv" pip compile --no-config --no-python-downloads \
            --no-header --python "$base_python" --output-file "$stage_dir/resolved.txt" \
            "$stage_dir/requirements.txt"
    else
        : > "$stage_dir/resolved.txt"
    fi

    if [[ -d $target_env/.venv ]]; then
        venv_backup="$target_env/.tmp/.venv-backup.$$"
        rm -rf -- "$venv_backup"
        mv -- "$target_env/.venv" "$venv_backup"
    fi

    env -u CONDA_PREFIX -u PYTHONHOME -u PYTHONPATH -u VIRTUAL_ENV PYTHONNOUSERSITE=1 \
        UV_CACHE_DIR="$uv_cache" "$uv" venv --no-config --no-python-downloads \
        --python "$base_python" "$target_env/.venv"
    if [[ -s $stage_dir/resolved.txt ]]; then
        env -u CONDA_PREFIX -u PYTHONHOME -u PYTHONPATH -u VIRTUAL_ENV PYTHONNOUSERSITE=1 \
            UV_CACHE_DIR="$uv_cache" "$uv" pip sync --no-config --no-python-downloads \
            --python "$target_env/.venv/bin/python" "$stage_dir/resolved.txt"
    fi
}

synchronize() {
    if ! write_combined_requirements; then
        remove_python_environment
        return
    fi

    local base_python="$target_env/python/bin/python3"
    if [[ ! -x $base_python ]]; then
        error "Python interpreter is missing from the Kez environment: $base_python"
        exit 1
    fi

    local uv real_python signature rebuild=true
    uv=$(uv_executable) || exit 1
    real_python=$(readlink -f -- "$base_python")
    signature="$real_python $(python_signature "$base_python")"
    printf '%s\n' "$signature" > "$stage_dir/base.txt"

    if [[ -x $target_env/.venv/bin/python && -f $target_env/.kez-python/base.txt &&
        -f $target_env/.kez-python/requirements.txt ]] &&
        cmp -s -- "$stage_dir/base.txt" "$target_env/.kez-python/base.txt" &&
        cmp -s -- "$stage_dir/requirements.txt" "$target_env/.kez-python/requirements.txt"; then
        rebuild=false
    fi

    local system_prefix=${KEZ_SYSTEM:-}
    if [[ -z $system_prefix ]]; then
        : "${KEZ_WORKDIR:?KEZ_WORKDIR is required to locate the private runtime}"
        system_prefix="$KEZ_WORKDIR/$(yq -r '.paths.system' "$KEZ_HOME/manifest.yaml")"
    fi
    local cxx_runtime=$system_prefix
    if [[ -f $target_env/.kez-runtime-identity ]]; then
        local identity_line
        while IFS= read -r identity_line; do
            if [[ $identity_line == cxx_runtime=* ]]; then
                cxx_runtime=${identity_line#cxx_runtime=}
                break
            fi
        done < "$target_env/.kez-runtime-identity"
    fi
    "${KEZ_HOME}/bin/kez_runtime" check-profile "$target_env" --system "$system_prefix" \
        --cxx-runtime-root "$cxx_runtime"
    if [[ $rebuild == true ]]; then
        rebuild_virtual_environment "$base_python" "$uv"
        local -a runtime_args=(--allow-root "$target_env"
            --cxx-runtime-root "$cxx_runtime" --profile-root "$target_env")
        # The copied interpreter's $ORIGIN now points into .venv/bin.
        # Shared CPython builds still load libpython from the base prefix.
        if [[ -d $target_env/python/lib ]]; then
            runtime_args+=(--library-directory "$target_env/python/lib")
        fi
        if [[ -n ${KEZ_WORKDIR:-} ]]; then
            runtime_args+=(--allow-root "$KEZ_WORKDIR")
            local vendors_prefix
            vendors_prefix=$(yq -r '.paths.vendors' "$KEZ_HOME/manifest.yaml")
            if [[ $vendors_prefix != /* ]]; then
                vendors_prefix="$KEZ_WORKDIR/$vendors_prefix"
            fi
            runtime_args+=(--allow-root "$vendors_prefix" --import-root "$vendors_prefix")
            if [[ -f ${KEZ_WORKDIR}/config.yaml ]]; then
                local external_name external_prefix
                while IFS=$'\t' read -r external_name external_prefix; do
                    [[ -n $external_prefix ]] || continue
                    runtime_args+=(--external "$external_name"
                        --external-directory "$external_prefix/lib"
                        --external-directory "$external_prefix/lib64")
                done < <(yq -r '.settings.external // {} | to_entries[] |
                    select(.value.prefix != null and .value.prefix != "") |
                    [.key, .value.prefix] | @tsv' "${KEZ_WORKDIR}/config.yaml")
            fi
        fi
        # Give this environment its own ELF interpreter so its GNU runtime can
        # be loaded before extension plugins, without changing the shared base.
        "${KEZ_HOME}/bin/kez_runtime" materialize-python "$target_env/.venv"
        "${KEZ_HOME}/bin/kez_runtime" \
            finalize "$target_env/.venv" --system "$system_prefix" \
            "${runtime_args[@]}"
        success "Synchronized Python virtual environment: $target_env/.venv"
    elif [[ -f $target_env/.kez-python/resolved.txt ]]; then
        cp -- "$target_env/.kez-python/resolved.txt" "$stage_dir/resolved.txt"
    else
        : > "$stage_dir/resolved.txt"
    fi
    refresh_package_paths
    replace_state
    if [[ -n $venv_backup && -d $venv_backup ]]; then
        rm -rf -- "$venv_backup"
    fi
    venv_backup=
}

if (( $# < 1 )); then
    usage
fi

mode=$1
shift
case $mode in
    sync-plan)
        (( $# == 2 )) || usage
        prepare_stage "$1"
        apply_plan_declarations "$2"
        synchronize
        ;;
    remove-package)
        (( $# == 2 )) || usage
        prepare_stage "$1"
        remove_package_declaration "$2"
        synchronize
        ;;
    register-package)
        (( $# == 2 )) || usage
        target_env=$1
        if [[ -d $target_env/.venv ]]; then
            register_package_paths "$2"
        fi
        ;;
    *) usage ;;
esac
