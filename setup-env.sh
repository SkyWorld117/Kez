#!/usr/bin/env bash

# Run setup with local scratch variables and explicit status checks. This file
# is sourced into the user's shell, so it must not change shell options.
_kez_setup_environment() {
    local script_dir system_path utilities_path modulefiles util_dir
    local architecture yq_version yq_arch_suffix
    script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)" || return 1
    source "${script_dir}/scripts/colored_io.sh" || return 1

    if [[ -z ${KEZ_WORKDIR:-} ]]; then
        error "KEZ_WORKDIR is not set. Please set it to the desired work directory for Kez (e.g., export KEZ_WORKDIR=~/.kez)."
        return 1
    fi
    if [[ ! -f ${KEZ_WORKDIR}/config.yaml ]]; then
        mkdir -p "${KEZ_WORKDIR}" || return 1
        cp "${script_dir}/configs/config.yaml" "${KEZ_WORKDIR}/config.yaml" || return 1
        info "Created ${KEZ_WORKDIR}/config.yaml with defaults. Review and customize it as needed."
    fi
    export KEZ_HOME="${script_dir}"

    if [[ ":$PATH:" != *":${KEZ_WORKDIR}/bin:"* ]]; then
        export PATH="${KEZ_WORKDIR}/bin:${PATH}"
    fi

    architecture=$(uname -m) || return 1
    case $architecture in
        x86_64) export KEZ_ARCH=x86_64; yq_arch_suffix=_amd64 ;;
        aarch64|arm64) export KEZ_ARCH=arm64; yq_arch_suffix=_arm64 ;;
        *) error "Unsupported architecture: $architecture"; return 1 ;;
    esac

    if ! command -v yq &> /dev/null; then
        info "yq is not installed. It will be installed in ${KEZ_WORKDIR}/bin."
        mkdir -p "${KEZ_WORKDIR}/bin" || return 1
        yq_version=$(sed -nE 's/^[[:space:]]*yq:[[:space:]]*([^[:space:]]+).*$/\1/p' \
            "${KEZ_HOME}/manifest.yaml") || return 1
        if [[ -z $yq_version ]]; then
            error "No yq version found in ${KEZ_HOME}/manifest.yaml"
            return 1
        fi
        if [[ $yq_version == latest ]]; then
            wget --quiet --show-progress --output-document="${KEZ_WORKDIR}/bin/yq" \
                "https://github.com/mikefarah/yq/releases/latest/download/yq_linux${yq_arch_suffix}" || return 1
        else
            wget --quiet --show-progress --output-document="${KEZ_WORKDIR}/bin/yq" \
                "https://github.com/mikefarah/yq/releases/download/v${yq_version}/yq_linux${yq_arch_suffix}" || return 1
        fi
        chmod +x "${KEZ_WORKDIR}/bin/yq" || return 1
    fi

    export KEZ_DB="${KEZ_HOME}/database"
    KEZ_ENV="${KEZ_WORKDIR}/$(yq -r '.paths.environment' "${KEZ_HOME}/manifest.yaml")" || return 1
    system_path="${KEZ_WORKDIR}/$(yq -r '.paths.system' "${KEZ_HOME}/manifest.yaml")" || return 1
    utilities_path="${KEZ_WORKDIR}/$(yq -r '.paths.utilities' "${KEZ_HOME}/manifest.yaml")" || return 1
    export KEZ_ENV KEZ_SYSTEM="${system_path}"
    if [[ -f ${system_path}/share/kez/compatibility.conf ]]; then
        "${system_path}/bin/kez_runtime" preflight "${system_path}" >/dev/null || return 1
    fi

    if [[ -d ${system_path}/bin && ":$PATH:" != *":${system_path}/bin:"* ]]; then
        export PATH="${system_path}/bin:${PATH}"
    fi
    for util_dir in "${utilities_path}"/*; do
        [[ -d ${util_dir}/bin ]] || continue
        if [[ ":$PATH:" != *":${util_dir}/bin:"* ]]; then
            export PATH="${util_dir}/bin:${PATH}"
        fi
    done
    if [[ -d ${utilities_path}/.venv/bin &&
        ":$PATH:" != *":${utilities_path}/.venv/bin:"* ]]; then
        export PATH="${utilities_path}/.venv/bin:${PATH}"
    fi

    source "${KEZ_HOME}/main.sh" || return 1
    source "${KEZ_HOME}/completion.bash" || return 1
    KEZ_NPROC=$(yq -r '.settings.n_proc_for_build' "${KEZ_WORKDIR}/config.yaml") || return 1
    KEZ_NJOBS=$(yq -r '.settings.max_n_jobs_for_build' "${KEZ_WORKDIR}/config.yaml") || return 1
    export KEZ_NPROC KEZ_NJOBS

    source "${KEZ_HOME}/scripts/external_compilers.sh" || return 1
    _kez_setup_compilers || return 1
    unset -f _kez_setup_compilers

    modulefiles="${KEZ_WORKDIR}/$(yq -r '.paths.modulefiles' "${KEZ_HOME}/manifest.yaml")" || return 1
    mkdir -p "${modulefiles}" || return 1
    if [[ ":${MODULEPATH:-}:" != *":${modulefiles}:"* ]]; then
        export MODULEPATH="${modulefiles}:${MODULEPATH:-}"
    fi
}

if _kez_setup_environment; then
    unset -f _kez_setup_environment _kez_setup_compilers colored_print info warning error success
else
    if declare -F error >/dev/null; then error "Kez environment setup failed."; fi
    unset -f _kez_setup_environment _kez_setup_compilers colored_print info warning error success
    return 1 2>/dev/null || exit 1
fi
