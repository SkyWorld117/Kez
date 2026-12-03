#!/usr/bin/env bash

# Execute the shell plan emitted by the C++ command-line parser. Package metadata is never
# reparsed here: this script owns only process execution, installed-state tracking, and cleanup.

set -Eeuo pipefail

SPINNER_INTERVAL_MS=40
ANIMATION_INTERVAL=0.02
PYTHON_ENVIRONMENT_PACKAGE=.kez-python-environment

# Ensure KEZ_HOME is set; default to the project root (parent of the scripts directory)
: ${KEZ_HOME:=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)}
source "${KEZ_HOME}/scripts/colored_io.sh"

if [[ $# -lt 2 || $# -gt 3 ]]; then
    error "Usage: install.sh <environment> <plan> [--force]"
    exit 2
fi

target_env=$1
plan_file=$2
force=false
if [[ ${3:-} == "--force" ]]; then
    force=true
elif [[ -n ${3:-} ]]; then
    error "Unknown option: $3"
    exit 2
fi

if [[ ! -f $plan_file ]] || [[ $(head -n 1 -- "$plan_file") != "# kez-install-plan-v1" ]]; then
    error "Invalid Kez installation plan: $plan_file"
    exit 2
fi

if [[ ! ${KEZ_NJOBS:-} =~ ^[1-9][0-9]*$ ]]; then
    error "KEZ_NJOBS must be a positive integer"
    exit 2
fi

# Application environments store an ordered sequence of package names.  The
# system environment built by init.sh stores a package-to-version map instead.
state_format=${KEZ_INSTALL_STATE_FORMAT:-sequence}
if [[ $state_format != sequence && $state_format != map ]]; then
    error "KEZ_INSTALL_STATE_FORMAT must be 'sequence' or 'map'"
    exit 2
fi

mkdir -p -- "$target_env/.tmp" "$target_env/logs"
target_env=$(realpath -- "$target_env")
state_file="$target_env/state.yaml"
plan_runtime_dir=$(mktemp -d "$target_env/.tmp/.kez-plan.XXXXXX")

cleanup_runtime() {
    rm -rf -- "$plan_runtime_dir"
}
trap cleanup_runtime EXIT

declare -a plan_packages=()
declare -a package_status=()
declare -a package_command_counts=()
declare -a package_command_progress=()
declare -a package_exit_status=()
declare -a package_pids=()
declare -a package_uses_python_environment=()
declare -a package_is_python_distribution=()
declare -a package_state_prefixes=()
declare -a package_fingerprints=()
declare -a failed_package_indices=()
declare -a started_package_indices=()
declare -a progress_ui_dirty=()
declare -A package_indices=()
current_package_index=-1
running_count=0
python_environment_declared=false

sanitize_name() {
    local value=$1
    value=${value//[^A-Za-z0-9_.@+-]/_}
    if [[ -z $value ]]; then
        value=package
    fi
    printf '%s\n' "$value"
}

package_log_file() {
    printf '%s/logs/%s.log\n' "$target_env" "$(sanitize_name "$1")"
}

package_work_dir() {
    printf '%s/.tmp/%s\n' "$target_env" "$(sanitize_name "$1")"
}

package_is_recorded() {
    local state_file="${package_state_prefixes[${package_indices[$1]}]}/state.yaml"
    [[ -f $state_file ]] || return 1
    if [[ $state_format == map ]]; then
        PACKAGE_NAME=$1 yq -e '.state | has(strenv(PACKAGE_NAME))' "$state_file" >/dev/null 2>&1
    else
        grep -Fqx -- "  - $1" "$state_file"
    fi
}

package_matches_plan() {
    local package=$1
    local index=${package_indices[$package]}
    package_is_recorded "$package" || return 1
    [[ -n ${package_fingerprints[$index]} ]] || return 0
    local record="${package_state_prefixes[$index]}/.kez/installed/$(sanitize_name "$package").yaml"
    [[ -f $record ]] && cmp -s -- "$plan_runtime_dir/$index/fingerprint" "$record.fingerprint"
}

mark_package_installed() {
    local package=$1
    local index=$2
    local state_file="${package_state_prefixes[$index]}/state.yaml"

    if [[ $package == "$PYTHON_ENVIRONMENT_PACKAGE" ]]; then
        return 0
    fi

    if [[ ${package_uses_python_environment[$index]} == true &&
        -d $target_env/.venv && -n ${KEZ_HOME:-} ]]; then
        bash "$KEZ_HOME/scripts/python_env.sh" register-package "$target_env" "$package" || return 1
    fi

    if package_is_recorded "$package"; then
        return 0
    fi

    mkdir -p -- "${package_state_prefixes[$index]}" || return 1
    if [[ ! -f $state_file ]]; then printf 'state:\n' > "$state_file" || return 1; fi

    if [[ -n ${package_fingerprints[$index]} ]]; then
        local record="${package_state_prefixes[$index]}/.kez/installed/$(sanitize_name "$package").yaml"
        mkdir -p -- "$(dirname -- "$record")" || return 1
        cp -- "$plan_runtime_dir/$index/provenance.yaml" "$record.tmp.$$" || return 1
        chmod 600 -- "$record.tmp.$$" || return 1
        mv -f -- "$record.tmp.$$" "$record" || return 1
        cp -- "$plan_runtime_dir/$index/fingerprint" "$record.fingerprint.tmp.$$" || return 1
        chmod 600 -- "$record.fingerprint.tmp.$$" || return 1
        mv -f -- "$record.fingerprint.tmp.$$" "$record.fingerprint" || return 1
    fi

    # Publish success immediately, inserting before an already-recorded sibling
    # if it was dispatched later. Ledger order must not delay dependent builds.
    local started_index anchor= found=false temporary
    for started_index in "${started_package_indices[@]}"; do
        if [[ $started_index == "$index" ]]; then found=true; continue; fi
        if [[ $found == true && ${package_status[$started_index]} == done &&
            ${package_state_prefixes[$started_index]} == "${package_state_prefixes[$index]}" &&
            ${plan_packages[$started_index]} != "$PYTHON_ENVIRONMENT_PACKAGE" ]]; then
            anchor=${plan_packages[$started_index]}
            break
        fi
    done

    if [[ $state_format == map ]]; then
        local version_file="$plan_runtime_dir/$index/version"
        local version
        if [[ ! -s $version_file ]]; then
            error "Package $package did not report its installed version"
            return 2
        fi
        version=$(<"$version_file")
        if [[ -z $anchor ]]; then
            PACKAGE_NAME=$package PACKAGE_VERSION=$version \
                yq -i '.state[strenv(PACKAGE_NAME)] = strenv(PACKAGE_VERSION)' "$state_file"
        else
            PACKAGE_NAME=$package PACKAGE_VERSION=$version PACKAGE_ANCHOR=$anchor yq -i '
                (.state | to_entries) as $entries |
                ($entries | to_entries | .[] |
                    select(.value.key == strenv(PACKAGE_ANCHOR)) | .key) as $position |
                .state = (($entries | .[:$position]) +
                    [{"key": strenv(PACKAGE_NAME), "value": strenv(PACKAGE_VERSION)}] +
                    ($entries | .[$position:]) | from_entries)' "$state_file"
        fi
    else
        if [[ -z $anchor ]]; then
            printf '  - %s\n' "$package" >> "$state_file"
        else
            temporary=$(mktemp "${state_file}.tmp.XXXXXX") || return 1
            local line
            while IFS= read -r line || [[ -n $line ]]; do
                if [[ $line == "  - $anchor" ]]; then printf '  - %s\n' "$package"; fi
                printf '%s\n' "$line"
            done < "$state_file" > "$temporary" || { rm -f -- "$temporary"; return 1; }
            mv -f -- "$temporary" "$state_file"
        fi
    fi
}

cleanup_package_work_dir() {
    rm -rf -- "$(package_work_dir "$1")"
}

# Hold locks for every environment this plan can modify, including shared
# compiler prerequisites. Canonical paths make aliases contend for one lock.
# A competing installer fails before inspecting or modifying installed state.
lock_install_environments() {
    local prefix descriptor
    local -a prefixes=("$target_env")
    for prefix in "${package_state_prefixes[@]}"; do
        mkdir -p -- "$prefix"
        prefixes+=("$(realpath -- "$prefix")")
    done
    while IFS= read -r -d '' prefix; do
        exec {descriptor}> "$prefix/.kez-install.lock"
        if ! flock -n "$descriptor"; then
            error "Another installation is using environment: $prefix"
            exit 75
        fi
    done < <(printf '%s\0' "${prefixes[@]}" | sort -zu)
}

# A rebuild may overwrite installed files before failing. Remove the success
# marker before any package in the rebuild plan starts, including dependents
# that will remain pending if their prerequisite fails.
invalidate_package_state() {
    local package=$1
    local state_file="${package_state_prefixes[${package_indices[$package]}]}/state.yaml"
    local temporary
    package_is_recorded "$package" || return 0
    # Older environments have only state.yaml. Keep their package names before
    # clearing success markers so a failed first rebuild can be reconfigured.
    local record="${package_state_prefixes[${package_indices[$package]}]}/.kez/installed/$(sanitize_name "$package").yaml"
    if [[ $state_format == sequence && ! -f $record ]]; then
        local yaml_package=${package//\'/\'\'}
        mkdir -p -- "$(dirname -- "$record")"
        (umask 077; printf "package: '%s'\n" "$yaml_package" > "$record.tmp.$$")
        mv -f -- "$record.tmp.$$" "$record"
    fi
    temporary=$(mktemp "${state_file}.tmp.XXXXXX")
    if [[ $state_format == map ]]; then
        PACKAGE_NAME=$package yq 'del(.state[strenv(PACKAGE_NAME)])' "$state_file" > "$temporary"
    else
        grep -Fvx -- "  - $package" "$state_file" > "$temporary"
    fi
    mv -f -- "$temporary" "$state_file"
}

mark_dirty() {
    progress_ui_dirty[$1]=1
}

kez_plan_begin() {
    if (( current_package_index >= 0 )); then
        error "Invalid installation plan: nested package"
        return 2
    fi

    local package=$1
    if [[ -n ${package_indices[$package]+set} ]]; then
        error "Invalid installation plan: duplicate package '$package'"
        return 2
    fi

    local index=${#plan_packages[@]}
    plan_packages+=("$package")
    package_indices["$package"]=$index
    package_status[$index]=pending
    package_command_counts[$index]=0
    package_command_progress[$index]=0
    package_exit_status[$index]=
    package_pids[$index]=
    package_uses_python_environment[$index]=false
    package_is_python_distribution[$index]=false
    package_state_prefixes[$index]=$target_env
    package_fingerprints[$index]=
    mkdir -p -- "$plan_runtime_dir/$index"
    : > "$plan_runtime_dir/$index/dependencies"
    : > "$plan_runtime_dir/$index/python-requirements"
    printf '%s\n' "$package" > "$plan_runtime_dir/$index/package-name"
    printf '0\n' > "$plan_runtime_dir/$index/progress"
    current_package_index=$index
}

kez_plan_provenance() {
    if (( current_package_index < 0 )) || [[ $# != 2 || ! $1 =~ ^[0-9a-f]{1,16}$ ]]; then
        error "Invalid installation plan: malformed build provenance"
        return 2
    fi
    package_fingerprints[$current_package_index]=$1
    printf '%s\n' "$1" > "$plan_runtime_dir/$current_package_index/fingerprint"
    printf '%s\n' "$2" > "$plan_runtime_dir/$current_package_index/provenance.yaml"
}

kez_plan_state_prefix() {
    if (( current_package_index < 0 )) || [[ $state_format != sequence || $# != 1 ||
        $1 != /* || $1 == / ]]; then
        error "Invalid installation plan: state prefix requires an absolute environment path"
        return 2
    fi
    package_state_prefixes[$current_package_index]=$1
}

kez_plan_requires_python() {
    if (( current_package_index < 0 )); then
        error "Invalid installation plan: Python environment marker outside a package"
        return 2
    fi
    if [[ ${package_uses_python_environment[$current_package_index]} == false ]]; then
        package_uses_python_environment[$current_package_index]=true
        : > "$plan_runtime_dir/$current_package_index/uses-python-environment"
        printf '%s\n' "$PYTHON_ENVIRONMENT_PACKAGE" \
            >> "$plan_runtime_dir/$current_package_index/dependencies"
    fi
}

kez_plan_python_provider() {
    if (( current_package_index < 0 )) ||
        [[ ${plan_packages[$current_package_index]} != python ]]; then
        error "Invalid installation plan: Python provider marker outside the python package"
        return 2
    fi
    python_environment_declared=true
    : > "$plan_runtime_dir/$current_package_index/provides-python-environment"
}

kez_plan_python_distribution() {
    if (( current_package_index < 0 )); then
        error "Invalid installation plan: Python distribution outside a package"
        return 2
    fi
    if [[ $1 == *$'\n'* || $1 == *$'\r'* || -z $1 ]]; then
        error "Invalid installation plan: malformed Python distribution"
        return 2
    fi
    package_is_python_distribution[$current_package_index]=true
    kez_plan_requires_python
    printf '%s\n' "$1" >> "$plan_runtime_dir/$current_package_index/python-requirements"
}

kez_plan_depends() {
    if (( current_package_index < 0 )); then
        error "Invalid installation plan: dependency outside a package"
        return 2
    fi
    printf '%s\n' "$1" >> "$plan_runtime_dir/$current_package_index/dependencies"
}

kez_plan_command() {
    if (( current_package_index < 0 )); then
        error "Invalid installation plan: command outside a package"
        return 2
    fi

    local count=${package_command_counts[$current_package_index]}
    printf '%s' "$1" > "$plan_runtime_dir/$current_package_index/command-$count"
    package_command_counts[$current_package_index]=$((count + 1))
}

kez_plan_end() {
    if (( current_package_index < 0 )); then
        error "Invalid installation plan: package end without package"
        return 2
    fi
    current_package_index=-1
}

# The plan contains only shell-quoted calls to the functions above. Commands from package metadata
# are evaluated exclusively by run_package_body after dependency scheduling.
source "$plan_file"

if (( current_package_index >= 0 )); then
    error "Invalid installation plan: package was not closed"
    exit 2
fi

# Python distributions are ordinary Kez package nodes, but their virtual
# environment is shared. Add one internal scheduling node so the complete
# distribution set is installed after CPython and before those nodes and their
# native dependents.
python_environment_required=$python_environment_declared
if [[ -d $target_env/.kez-python ]]; then
    python_environment_required=true
fi
for index in "${!plan_packages[@]}"; do
    if [[ ${package_uses_python_environment[$index]} == true ]]; then
        python_environment_required=true
        break
    fi
done
if [[ $python_environment_required == true ]]; then
    kez_plan_begin "$PYTHON_ENVIRONMENT_PACKAGE"
    if [[ -n ${package_indices[python]+set} ]]; then
        kez_plan_depends python
    fi
    # Native Kez dependencies of a Python distribution must be available
    # before uv starts. Other Python distributions are part of this same
    # transaction and therefore must not become prerequisites of the barrier.
    for distribution_index in "${!plan_packages[@]}"; do
        [[ ${package_is_python_distribution[$distribution_index]} == true ]] || continue
        while IFS= read -r dependency; do
            if [[ -z $dependency || $dependency == python ||
                $dependency == "$PYTHON_ENVIRONMENT_PACKAGE" ||
                -z ${package_indices[$dependency]+set} ]]; then
                continue
            fi
            dependency_index=${package_indices[$dependency]}
            if [[ ${package_is_python_distribution[$dependency_index]} == false ]]; then
                kez_plan_depends "$dependency"
            fi
        done < "$plan_runtime_dir/$distribution_index/dependencies"
    done
    if [[ -z ${KEZ_HOME:-} ]]; then
        error "KEZ_HOME is required to prepare a Python virtual environment"
        exit 2
    fi
    printf -v python_environment_command 'bash %q sync-plan %q %q' \
        "$KEZ_HOME/scripts/python_env.sh" "$target_env" "$plan_runtime_dir"
    kez_plan_command "$python_environment_command"
    kez_plan_end
    unset python_environment_command
fi

lock_install_environments
if [[ ! -f $state_file ]]; then
    printf 'state:\n' > "$state_file"
fi

for index in "${!plan_packages[@]}"; do
    package=${plan_packages[$index]}
    if [[ $package == "$PYTHON_ENVIRONMENT_PACKAGE" ]]; then
        continue
    fi
    if [[ $force == false ]] && package_matches_plan "$package"; then
        package_status[$index]=skipped
        package_command_progress[$index]=${package_command_counts[$index]}
        mark_dirty "$index"
    else
        invalidate_package_state "$package"
    fi
done

# Interactive installations keep one terminal row per package and redraw the
# rows in place. Redirected output receives the same initial overview followed
# only by terminal state changes, so logs remain readable and free of cursor
# control sequences.
progress_ui_interactive=false
if [[ -t 1 && -t 2 && ${TERM:-dumb} != dumb ]]; then
    progress_ui_interactive=true
fi
progress_ui_rendered=false
progress_ui_package_width=0
progress_ui_step_width=1
for index in "${!plan_packages[@]}"; do
    package=${plan_packages[$index]}
    if (( ${#package} > progress_ui_package_width )); then
        progress_ui_package_width=${#package}
    fi
    command_count=${package_command_counts[$index]}
    if (( ${#command_count} > progress_ui_step_width )); then
        progress_ui_step_width=${#command_count}
    fi
done
unset command_count index package
progress_ui_spinners=('-' '\' '|' '/')
progress_ui_start_time=0
progress_bar_width=15

update_package_progress() {
    local index=$1
    local progress_file="$plan_runtime_dir/$index/progress"
    local progress
    local total=${package_command_counts[$index]}

    if [[ -s $progress_file ]] && IFS= read -r progress < "$progress_file" && \
        [[ $progress =~ ^[0-9]+$ ]]; then
        if (( progress > total )); then
            progress=$total
        fi
        package_command_progress[$index]=$progress
    fi
}

# The TUI owns this private path. Publish whole snapshots separately from the
# append-only console log, without exposing terminal control codes to workers.
publish_tui_progress() {
    [[ -n ${KEZ_TUI_PROGRESS:-} ]] || return 0
    local index
    for index in "${!plan_packages[@]}"; do
        if [[ ${package_status[$index]} == running ]]; then
            update_package_progress "$index"
        fi
    done
    (
        umask 077
        exec > "$KEZ_TUI_PROGRESS.tmp"
        printf 'kez-progress-v1\0'
        for index in "${!plan_packages[@]}"; do
            printf '%s\0%s\0%s\0%s\0' "${plan_packages[$index]}" \
                "${package_status[$index]}" "${package_command_progress[$index]}" \
                "${package_command_counts[$index]}"
        done
    )
    mv -f -- "$KEZ_TUI_PROGRESS.tmp" "$KEZ_TUI_PROGRESS"
}

repeat_progress_character() {
    local character=$1
    local count=$2
    progress_repeated=''
    if (( count > 0 )); then
        printf -v progress_repeated '%*s' "$count" ''
        progress_repeated=${progress_repeated// /$character}
    fi
}

print_package_progress() {
    local index=$1
    local active_ordinal=${2:-0}
    local spinner_base=${3:-0}
    local package=${plan_packages[$index]}
    local status=${package_status[$index]}
    local total=${package_command_counts[$index]}
    local progress=${package_command_progress[$index]}
    local padding=$((progress_ui_package_width + 2 - ${#package}))
    local filled_width=0
    local bar
    local level=info
    local suffix=''
    local count_text
    local message

    if [[ $status == running ]]; then
        update_package_progress "$index"
        progress=${package_command_progress[$index]}
    elif [[ $status == complete || $status == done || $status == skipped ]]; then
        progress=$total
    fi

    # Normalize progress to a fixed-width bar so all packages
    # have the same visual length regardless of command count.
    if (( total > 0 )); then
        filled_width=$(( progress * progress_bar_width / total ))
    fi

    case $status in
        running)
            if (( filled_width >= progress_bar_width )); then
                # All commands done but process not yet collected.
                # No room for the spinner — show a full bar instead
                # of appending the spinner past the bar boundary.
                repeat_progress_character '#' "$progress_bar_width"
                bar=$progress_repeated
            else
                repeat_progress_character '#' "$filled_width"
                local filled=$progress_repeated
                local unfilled_width=$(( progress_bar_width - filled_width - 1 ))
                repeat_progress_character '.' "$unfilled_width"
                bar="${filled}${progress_ui_spinners[$(((spinner_base + active_ordinal) % 4))]}${progress_repeated}"
            fi
            ;;
        complete | done)
            repeat_progress_character '#' "$progress_bar_width"
            bar=$progress_repeated
            level=success
            ;;
        skipped)
            repeat_progress_character '#' "$progress_bar_width"
            bar=$progress_repeated
            level=warning
            suffix=' (already installed)'
            ;;
        failed)
            if (( filled_width >= progress_bar_width - 1 )); then
                repeat_progress_character '#' "$((progress_bar_width - 1))"
                bar="${progress_repeated}!"
            else
                repeat_progress_character '#' "$filled_width"
                local filled=$progress_repeated
                local unfilled_width=$(( progress_bar_width - filled_width - 1 ))
                repeat_progress_character '.' "$unfilled_width"
                bar="${filled}!${progress_repeated}"
            fi
            level=error
            suffix=' (failed)'
            ;;
        *)
            repeat_progress_character '.' "$progress_bar_width"
            bar=$progress_repeated
            progress=0
            ;;
    esac

    printf -v count_text '%*d/%*d' "$progress_ui_step_width" "$progress" \
        "$progress_ui_step_width" "$total"
    printf -v message '%s:%*scommand %s [%s]%s' "$package" "$padding" '' "$count_text" "$bar" \
        "$suffix"
    colored_print "$level" "$message"
}

render_progress_ui() {
    local index
    local active_ordinal=0
    local line_count=${#plan_packages[@]}
    local spinner_base=0

    # Compute the time-based spinner frame once per render so all
    # running packages share the same base, giving them consistent
    # animation speed regardless of loop iteration duration.
    if (( progress_ui_start_time > 0 )); then
        local elapsed_ms=$(( ( $(date +%s%N) - progress_ui_start_time ) / 1000000 ))
        spinner_base=$(( elapsed_ms / SPINNER_INTERVAL_MS ))
    fi

    # Non-interactive: full dump once, then incremental per-completion only
    if [[ $progress_ui_interactive == false ]]; then
        if [[ $progress_ui_rendered == false ]]; then
            for index in "${!plan_packages[@]}"; do
                print_package_progress "$index" "$active_ordinal" "$spinner_base"
                if [[ ${package_status[$index]} == running ]]; then
                    active_ordinal=$((active_ordinal + 1))
                fi
            done
            progress_ui_rendered=true
        fi
        return 0
    fi

    # Interactive: move cursor to the top of the package list
    if [[ $progress_ui_rendered == true && line_count -gt 0 ]]; then
        printf '\033[%dA' "$line_count"
    fi

    for index in "${!plan_packages[@]}"; do
        if [[ ${package_status[$index]} == running || \
              ${progress_ui_dirty[$index]-} == 1 ]]; then
            # Carriage return + overwrite in-place. No \033[2K clear — the
            # static prefix up to "command " never changes, so rewriting it
            # without blanking first avoids visible flicker. Only the count
            # and progress bar differ between frames.
            printf '\r'
            print_package_progress "$index" "$active_ordinal" "$spinner_base"
            progress_ui_dirty[$index]=0
        elif [[ $progress_ui_rendered == true ]]; then
            # Unchanged line: advance cursor, leave old content visible
            printf '\n'
        else
            # First render: draw everything
            print_package_progress "$index" "$active_ordinal" "$spinner_base"
            progress_ui_dirty[$index]=0
        fi
        if [[ ${package_status[$index]} == running ]]; then
            active_ordinal=$((active_ordinal + 1))
        fi
    done
    progress_ui_rendered=true
}

info "Logs are available at $target_env/logs"
render_progress_ui

execute_package_command() {
    local command=$1
    local log_file=$2
    local status

    {
        printf '\n[%s] command\n' "$(date -Is)"
        printf '$ %s\n' "$command"
    } >> "$log_file"

    # Evaluate in the persistent, strict worker shell: preprocessing can change
    # directories and variables needed by later commands. An ERR trap reports
    # the failing command without putting eval in a conditional (which would
    # disable errexit throughout compound commands and called functions).
    trap 'status=$?; printf "[%s] failed with exit status %s\n" "$(date -Is)" "$status" >> "$log_file"; exit "$status"' ERR
    eval "$command" >> "$log_file" 2>&1
    trap - ERR
    printf '[%s] completed\n' "$(date -Is)" >> "$log_file"
}

# Keep interactive compiler/MPI/SDK selections out of recipe workers. The
# parent scheduler and caller retain their environment; recipe exports below
# establish the tools for each package and persist across its commands.
clear_interactive_toolchain() {
    local entry directory filtered= variable remove_entry previous_ifs=$IFS
    local -a remove_paths=()
    for directory in "${KEZ_COMPILER_PREFIX:-}" "${KEZ_MPI_PREFIX:-}" "${KEZ_VENDOR_PREFIX:-}" "${CUDA_HOME:-}"; do
        [[ -n $directory && $directory != "${KEZ_SYSTEM:-}" ]] && remove_paths+=("$directory/bin")
    done
    IFS=:
    for entry in $PATH; do
        remove_entry=false
        for directory in "${remove_paths[@]}"; do
            if [[ $entry == "$directory" ]]; then remove_entry=true; break; fi
        done
        if [[ $remove_entry == false ]]; then filtered+="${filtered:+:}$entry"; fi
    done
    IFS=$previous_ifs
    export PATH=$filtered
    hash -r
    unset CC CXX FC F77 F90 CPP MPICC MPICXX MPIFC MPIF77 MPIF90
    unset OMPI_CC OMPI_CXX OMPI_FC OMPI_F77 OMPI_F90
    unset MPICH_CC MPICH_CXX MPICH_FC MPICH_F77 MPICH_F90
    unset I_MPI_CC I_MPI_CXX I_MPI_FC I_MPI_F77 I_MPI_F90
    unset CUDACXX CUDAHOSTCXX CUDA_HOME CUDA_PATH CUDAToolkit_ROOT
    unset NVCC_PREPEND_FLAGS NVCC_APPEND_FLAGS NVCC_CCBIN GCC_EXEC_PREFIX COMPILER_PATH
    unset NVHPC_CUDA_HOME NVCOMPILER_CUDA_HOME NVLOCALRC
    unset ICXCFG ICPXCFG IFXCFG __INTEL_PRE_CFLAGS __INTEL_POST_CFLAGS
    unset __INTEL_PRE_FFLAGS __INTEL_POST_FFLAGS
    unset KEZ_CXX_RUNTIME KEZ_COMPILER KEZ_MPI KEZ_VENDOR
    for variable in ${!KEZ_COMPILER_@} ${!KEZ_MPI_@} ${!KEZ_VENDOR_@}; do unset "$variable"; done
    # Discovery starts from the private base. Recipes add their dependencies.
    unset CMAKE_PREFIX_PATH CMAKE_LIBRARY_PATH CMAKE_INCLUDE_PATH PKG_CONFIG_PATH PKG_CONFIG_LIBDIR
    if [[ -n ${KEZ_SYSTEM:-} && -d $KEZ_SYSTEM ]]; then
        export CMAKE_PREFIX_PATH=$KEZ_SYSTEM
        export PKG_CONFIG_PATH="$KEZ_SYSTEM/lib/pkgconfig:$KEZ_SYSTEM/lib64/pkgconfig:$KEZ_SYSTEM/share/pkgconfig"
    fi
}

run_package_body() {
    local index=$1
    local package=${plan_packages[$index]}
    local log_file
    local work_dir
    local command
    local command_index
    local status

    log_file=$(package_log_file "$package")
    work_dir=$(package_work_dir "$package")
    cleanup_package_work_dir "$package" || return 1
    mkdir -p -- "$work_dir" || return 1
    : > "$log_file" || return 1
    {
        printf 'Kez install log\n'
        printf 'Package: %s\n' "$package"
        printf 'Environment: %s\n' "$target_env"
        printf 'Started: %s\n' "$(date -Is)"
    } >> "$log_file"

    cd "$work_dir" || return 1
    if [[ ${package_uses_python_environment[$index]} == true ]]; then
        if [[ ! -x $target_env/.venv/bin/python ]]; then
            error "Python virtual environment is missing for package $package"
            return 1
        fi
        export VIRTUAL_ENV="$target_env/.venv"
        export PATH="$VIRTUAL_ENV/bin:$PATH"
        export PYTHONNOUSERSITE=1
        unset PYTHONHOME PYTHONPATH
    fi
    if [[ $state_format == map ]]; then
        export KEZ_PACKAGE_VERSION_FILE="$plan_runtime_dir/$index/version"
        rm -f -- "$KEZ_PACKAGE_VERSION_FILE"
    else
        unset KEZ_PACKAGE_VERSION_FILE
    fi
    for ((command_index = 0; command_index < package_command_counts[$index]; ++command_index)); do
        command=$(<"$plan_runtime_dir/$index/command-$command_index")
        execute_package_command "$command" "$log_file"
        status=$?
        if (( status != 0 )); then
            return "$status"
        fi
        printf '%s\n' "$((command_index + 1))" > "$plan_runtime_dir/$index/progress"
    done
    printf 'Finished: %s\n' "$(date -Is)" >> "$log_file"
    return 0
}

package_ready() {
    local index=$1
    local dependency
    local dependency_index
    local dependency_status

    while IFS= read -r dependency; do
        if [[ -z $dependency || -z ${package_indices[$dependency]+set} ]]; then
            continue
        fi
        dependency_index=${package_indices[$dependency]}
        dependency_status=${package_status[$dependency_index]}
        if [[ $dependency_status != done && $dependency_status != skipped ]]; then
            return 1
        fi
    done < "$plan_runtime_dir/$index/dependencies"
    return 0
}

next_ready_index=-1
find_next_ready_package() {
    local index
    next_ready_index=-1
    for index in "${!plan_packages[@]}"; do
        if [[ ${package_status[$index]} == pending ]] && package_ready "$index"; then
            next_ready_index=$index
            return 0
        fi
    done
    return 0
}

start_package() {
    local index=$1

    package_status[$index]=running
    mark_dirty "$index"
    rm -f -- "$plan_runtime_dir/$index/exit-status"
    (
        trap - EXIT
        set -e
        clear_interactive_toolchain
        run_package_body "$index"
        status=$?
        printf '%s\n' "$status" > "$plan_runtime_dir/$index/exit-status"
        exit "$status"
    ) &
    package_pids[$index]=$!
    started_package_indices+=("$index")
    (( running_count += 1 ))
}

has_pending_packages() {
    local index
    for index in "${!plan_packages[@]}"; do
        if [[ ${package_status[$index]} == pending ]]; then
            return 0
        fi
    done
    return 1
}

failure_status=0

finalize_completed_packages() {
    local index
    local package
    local completed_status

    for index in "${started_package_indices[@]}"; do
        [[ ${package_status[$index]} == complete ]] || continue
        package=${plan_packages[$index]}
        completed_status=${package_exit_status[$index]}
        if mark_package_installed "$package" "$index"; then
            package_status[$index]=done
            mark_dirty "$index"
            cleanup_package_work_dir "$package"
        else
            completed_status=$?
            package_exit_status[$index]=$completed_status
            package_status[$index]=failed
            mark_dirty "$index"
        fi

        if [[ ${package_status[$index]} == failed ]]; then
            failed_package_indices+=("$index")
            if (( failure_status == 0 )); then
                failure_status=$completed_status
            fi
        fi
    done
}

collect_completed_packages() {
    local index
    local pid
    local completed_status
    local running_pids
    local -a completed_indices=()

    # The exit-status file is the fast path. Checking Bash's job table as
    # well prevents a command that calls `exit` or receives a signal from
    # leaving the scheduler waiting forever before it can write that file.
    running_pids=$'\n'"$(jobs -pr)"$'\n'

    for index in "${!plan_packages[@]}"; do
        if [[ ${package_status[$index]} != running ]]; then
            continue
        fi

        pid=${package_pids[$index]}
        if [[ ! -s $plan_runtime_dir/$index/exit-status && \
            $running_pids == *$'\n'"$pid"$'\n'* ]]; then
            continue
        fi
        if wait "$pid" 2>/dev/null; then
            completed_status=0
        else
            completed_status=$?
        fi
        package_pids[$index]=
        running_count=$((running_count - 1))
        update_package_progress "$index"
        package_exit_status[$index]=$completed_status
        completed_indices+=("$index")

        if (( completed_status == 0 )); then
            package_status[$index]=complete
            package_command_progress[$index]=${package_command_counts[$index]}
        else
            package_status[$index]=failed
            failed_package_indices+=("$index")
            if (( failure_status == 0 )); then
                failure_status=$completed_status
            fi
        fi
        mark_dirty "$index"
    done

    finalize_completed_packages

    for index in "${completed_indices[@]}"; do
        if [[ $progress_ui_interactive == false ]]; then
            print_package_progress "$index"
        fi
    done
}

progress_ui_start_time=$(date +%s%N)
progress_tui_tick=0

while true; do
    started_package=false
    # Start as many ready packages as the job limit and failure status allow.
    while (( failure_status == 0 && running_count < KEZ_NJOBS )); do
        find_next_ready_package
        if (( next_ready_index < 0 )); then
            break
        fi
        start_package "$next_ready_index"
        started_package=true
    done

    if [[ $started_package == true ]] || (( progress_tui_tick == 0 )); then
        publish_tui_progress
    fi

    # If nothing is running, all pending packages have unmet dependencies
    # or we're out of work — exit the scheduling loop.
    if (( running_count == 0 )); then
        break
    fi

    # Poll every package instead of blocking on one PID. This keeps all active
    # indicators moving and lets newly-unblocked work start promptly.
    sleep "$ANIMATION_INTERVAL"
    collect_completed_packages
    progress_tui_tick=$(((progress_tui_tick + 1) % 5))
    if [[ $progress_ui_interactive == true ]]; then
        render_progress_ui
    fi
done
publish_tui_progress

for index in "${failed_package_indices[@]}"; do
    package=${plan_packages[$index]}
    log_file=$(package_log_file "$package")
    error "Package $package failed. Read log file: $log_file"
done

if (( failure_status == 0 )) && has_pending_packages; then
    error "Invalid installation plan: dependency cycle or missing dependency prevented progress"
    failure_status=2
fi

if [[ $state_format == sequence ]] && command -v yq >/dev/null 2>&1 && \
    [[ -n ${KEZ_HOME:-} && -n ${KEZ_WORKDIR:-} ]]; then
    modulefiles_path=$(yq -r '.paths.modulefiles' "$KEZ_HOME/manifest.yaml")
    if [[ $modulefiles_path == /* ]]; then
        modulefiles_dir=$modulefiles_path
    else
        modulefiles_dir="$KEZ_WORKDIR/$modulefiles_path"
    fi
    mkdir -p -- "$modulefiles_dir"
    declare -A module_environments=()
    if (( failure_status == 0 )); then module_environments["$target_env"]=1; fi
    for state_prefix in "${package_state_prefixes[@]}"; do
        if [[ $state_prefix != "$target_env" && -f $state_prefix/state.yaml ]]; then
            module_environments["$state_prefix"]=1
        fi
    done
    for state_prefix in "${!module_environments[@]}"; do
        modulefile="$modulefiles_dir/$(basename -- "$state_prefix")"
        modulefile_tmp="$modulefile.tmp.$$"
        "${KEZ_HOME}/scripts/gen_modulefile.sh" "$state_prefix" > "$modulefile_tmp"
        mv -f -- "$modulefile_tmp" "$modulefile"
        success "Updated module file: $modulefile"
    done
fi

if (( failure_status != 0 )); then exit "$failure_status"; fi
