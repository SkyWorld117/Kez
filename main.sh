#!/usr/bin/env bash

# Wrapper script that forwards arguments to the binary except:

# - `env activate <env>`
# - `env deactivate`
# - `compiler load <compiler>`
# - `compiler unload`
# - `mpi load <mpi>`
# - `mpi unload`
# - `vendor load <vendor>`
# - `vendor unload`
# - `factory enter <factory>`
# - `factory exit`
# These commands return bash instructions that this wrapper evaluates in the current shell.
# - `utilities add`     (run install, then update PATH directly in the shell)
# - `utilities remove`  (run remove, then remove bin/ from PATH in the shell)

kez () {
    ################################################
    # This is a wrapper function of Kez            #
    # The binary is located in ${KEZ_HOME}/bin/kez #
    ################################################

    # Image deployment must work before the dynamically linked CLI exists.
    if [[ ${1:-} == image && ${2:-} == deploy ]]; then
        local image_status=0
        bash "${KEZ_HOME}/scripts/image_deploy.sh" "${@:3}" || image_status=$?
        if (( image_status == 0 )) && [[ ${3:-} != --help && ${3:-} != -h ]]; then
            source "${KEZ_HOME}/setup-env.sh" || image_status=$?
        fi
        return "$image_status"
    fi

    if [ ! -f "${KEZ_HOME}/bin/kez" ]; then
        if [[ ${1:-} == image && ( -z ${2:-} || ${2:-} == --help || ${2:-} == -h ) ]]; then
            bash "${KEZ_HOME}/scripts/image_deploy.sh" --help
            return $?
        fi
        source "${KEZ_HOME}/scripts/colored_io.sh"

        if [ "${1:-}" == "init" ]; then
            local init_status=0
            bash "${KEZ_HOME}/scripts/init.sh" "${@:2}" || init_status=$?

            unset -f colored_print info warning error success
            if (( init_status == 0 )) && [[ ${2:-} != --help && ${2:-} != -h ]]; then
                source "${KEZ_HOME}/setup-env.sh" || init_status=$?
            fi
            return "${init_status}"
        fi

        error "Kez is not initialized. Please run 'kez init' to initialize Kez before using other commands."
        unset -f colored_print info warning error success
        return 1
    fi

    local intercept=0

    if [[ "${1:-}" == "env" && ( "${2:-}" == "activate" || "${2:-}" == "deactivate" ) ]]; then
        intercept=1
    elif [[ "${1:-}" == "compiler" && ( "${2:-}" == "load" || "${2:-}" == "unload" ) ]]; then
        intercept=1
    elif [[ "${1:-}" == "mpi" && ( "${2:-}" == "load" || "${2:-}" == "unload" ) ]]; then
        intercept=1
    elif [[ ${1:-} == vendor && ( ${2:-} == load || ${2:-} == unload ) ]]; then
        intercept=1
    elif [[ "${1:-}" == "factory" && ( "${2:-}" == "enter" || "${2:-}" == "exit" ) ]]; then
        intercept=1
    fi

    if [[ $intercept -eq 1 ]]; then
        local shell_commands ret=0
        shell_commands="$("${KEZ_HOME}/bin/kez" "$@")" || ret=$?
        if (( ret )); then
            return $ret
        fi
        eval "${shell_commands}"
    elif [[ ${1:-} == init ]]; then
        local init_status=0
        "${KEZ_HOME}/bin/kez" "$@" || init_status=$?
        if (( init_status == 0 )) && [[ ${2:-} != --help && ${2:-} != -h ]]; then
            source "${KEZ_HOME}/setup-env.sh" || init_status=$?
        fi
        return "$init_status"
    elif [[ "${1:-}" == "install" ]]; then
        "${KEZ_HOME}/bin/kez" "$@"
        local ret=$?
        if (( ret )); then
            return $ret
        fi

        # A successful install may add package bin directories or create the
        # environment's .venv. Refresh an active environment in this shell.
        if [[ -n ${KEZ_ACTIVE_ENV:-} ]]; then
            local _kez_active_env=$KEZ_ACTIVE_ENV
            local shell_commands
            shell_commands="$("${KEZ_HOME}/bin/kez" env deactivate)" || return $?
            eval "${shell_commands}"
            shell_commands="$("${KEZ_HOME}/bin/kez" env activate "${_kez_active_env}")" || return $?
            eval "${shell_commands}"
            unset _kez_active_env shell_commands
        fi
    elif [[ "${1:-}" == "utilities" && "${2:-}" == "add" ]]; then
        # Run install (output goes to terminal), then update PATH so
        # newly installed utilities are immediately available.
        "${KEZ_HOME}/bin/kez" "$@"
        local ret=$?
        if (( ret )); then
            return $ret
        fi
        local _kez_util_root _kez_util_dir
        _kez_util_root="${KEZ_WORKDIR}/$(yq -r '.paths.utilities' "${KEZ_HOME}/manifest.yaml")"
        for _kez_util_dir in "${_kez_util_root}"/*; do
            [[ -d "${_kez_util_dir}/bin" ]] || continue
            if [[ ":$PATH:" != *":${_kez_util_dir}/bin:"* ]]; then
                export PATH="${_kez_util_dir}/bin:${PATH}"
            fi
        done
        if [[ -d "${_kez_util_root}/.venv/bin" &&
            ":$PATH:" != *":${_kez_util_root}/.venv/bin:"* ]]; then
            export PATH="${_kez_util_root}/.venv/bin:${PATH}"
        fi
        unset _kez_util_root _kez_util_dir
    elif [[ "${1:-}" == "utilities" && "${2:-}" == "remove" ]]; then
        local _kez_pkg="${3:-}"
        if [[ -z $_kez_pkg ]]; then
            "${KEZ_HOME}/bin/kez" "$@"
            return $?
        fi
        local _kez_rm_dir _kez_util_root
        _kez_util_root="${KEZ_WORKDIR}/$(yq -r '.paths.utilities' "${KEZ_HOME}/manifest.yaml")"
        _kez_rm_dir="${_kez_util_root}/${_kez_pkg}/bin"
        "${KEZ_HOME}/bin/kez" "$@"
        local ret=$?
        if (( ret )); then
            return $ret
        fi
        local _kez_nw='' _kez_ifs _kez_p
        _kez_ifs="$IFS"; IFS=:
        for _kez_p in $PATH; do
            if [[ $_kez_p != "$_kez_rm_dir" &&
                ( $_kez_p != "${_kez_util_root}/.venv/bin" ||
                  -d "${_kez_util_root}/.venv/bin" ) ]]; then
                _kez_nw="${_kez_nw:+$_kez_nw:}$_kez_p"
            fi
        done
        IFS="$_kez_ifs"
        export PATH="$_kez_nw"
        unset _kez_nw _kez_ifs _kez_p _kez_rm_dir _kez_util_root _kez_pkg
    else
        "${KEZ_HOME}/bin/kez" "$@"
    fi
}

export -f kez
