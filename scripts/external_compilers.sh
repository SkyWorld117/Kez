#!/usr/bin/env bash

# Expose installed compiler drivers and their invocation-local runtime selection.
_kez_setup_compilers() {
    [[ -x $KEZ_SYSTEM/bin/gcc ]] || return 0
    local helper="$KEZ_HOME/bin/kez_runtime" commands default_compiler selected root
    [[ -x $helper ]] || return 0
    case :${CMAKE_PREFIX_PATH:-}: in
        *:"$KEZ_SYSTEM":*) ;;
        *) export CMAKE_PREFIX_PATH="$KEZ_SYSTEM${CMAKE_PREFIX_PATH:+:$CMAKE_PREFIX_PATH}" ;;
    esac
    for root in "$KEZ_SYSTEM/lib/pkgconfig" "$KEZ_SYSTEM/lib64/pkgconfig" "$KEZ_SYSTEM/share/pkgconfig"; do
        case :${PKG_CONFIG_PATH:-}: in
            *:"$root":*) ;;
            *) export PKG_CONFIG_PATH="$root${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}" ;;
        esac
    done
    local compiler_prefix=$KEZ_SYSTEM compiler_kind=gnu gnu_runtime=$KEZ_SYSTEM
    if [[ -n ${KEZ_COMPILER:-} && -n ${KEZ_COMPILER_PREFIX:-} ]]; then
        compiler_prefix=$KEZ_COMPILER_PREFIX
        compiler_kind=$KEZ_COMPILER_KIND
        gnu_runtime=$KEZ_CXX_RUNTIME
    fi
    local -a arguments=(compiler-env --system "$KEZ_SYSTEM" --compiler-prefix "$compiler_prefix"
        --compiler-kind "$compiler_kind" --cxx-runtime-root "$gnu_runtime")
    commands=$("$helper" "${arguments[@]}") || return 1
    eval "$commands" || return 1
    default_compiler=$(yq -r '.settings.default_compiler // "system"' "$KEZ_WORKDIR/config.yaml") || return 1
    if [[ -z ${KEZ_COMPILER:-} && $default_compiler != system && -x $KEZ_HOME/bin/kez ]]; then
        selected=${default_compiler//@/-}
        commands=$("$KEZ_HOME/bin/kez" compiler load "$selected") || return 1
        eval "$commands" || return 1
    fi
}
