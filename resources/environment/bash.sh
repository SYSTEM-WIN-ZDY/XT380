# XJ380's Bash environment bridge. This file never executes .env source text.
# The generated data slots contain validated names and literal values.
if [[ ${__xj380_env_installed-} == 1 ]]; then
    __xj380_env_refresh
    return 0
fi
__xj380_env_installed=1
declare -gA __xj380_env_managed=() __xj380_env_override=() __xj380_env_seen=() __xj380_env_inherited=()
__xj380_env_generation=
if [[ ${__xj380_env_bootstrap-} == 1 ]]; then
    for __xj380_name in ${XJ380_NATIVE_KEYS//:/ }; do
        [[ $__xj380_name =~ ^[a-zA-Z_][a-zA-Z_0-9]*$ && $__xj380_name != __xj380_* ]] || continue
        if [[ -v $__xj380_name ]]; then
            __xj380_env_inherited[$__xj380_name]=${!__xj380_name}
        fi
    done
    unset __xj380_name
fi

__xj380_env_begin()
{
    [[ $__xj380_env_generation != "$1" ]] || return 1
    __xj380_env_next=$1
    __xj380_env_seen=()
}

__xj380_env_set()
{
    local __xj380_name=$1 __xj380_value=$2 __xj380_declaration
    [[ $__xj380_name =~ ^[a-zA-Z_][a-zA-Z_0-9]*$ && $__xj380_name != __xj380_* ]] || return 0
    case $__xj380_name in XJ380_ENV_HOME|XJ380_ENV_FILE|XJ380_NATIVE_KEYS) return 0 ;; esac
    __xj380_env_seen[$__xj380_name]=1
    [[ ! -v __xj380_env_override[$__xj380_name] ]] || return 0
    if [[ -v __xj380_env_managed[$__xj380_name] ]]; then
        if [[ ! -v $__xj380_name || ${!__xj380_name} != "${__xj380_env_managed[$__xj380_name]}" ]]; then
            __xj380_env_override[$__xj380_name]=1
            unset "__xj380_env_managed[$__xj380_name]"
            return 0
        fi
    elif [[ -v __xj380_env_inherited[$__xj380_name] ]]; then
        if [[ ! -v $__xj380_name || ${!__xj380_name} != "${__xj380_env_inherited[$__xj380_name]}" ]]; then
            __xj380_env_override[$__xj380_name]=1
            return 0
        fi
    elif [[ -v $__xj380_name ]]; then
        # An explicitly empty Linux value also wins over a native value.
        __xj380_env_override[$__xj380_name]=1
        return 0
    fi
    __xj380_declaration=$(declare -p "$__xj380_name" 2>/dev/null) || :
    [[ ! $__xj380_declaration =~ ^declare\ -[^[:space:]]*r ]] || return 0
    if printf -v "$__xj380_name" '%s' "$__xj380_value" && export "$__xj380_name"; then
        __xj380_env_managed[$__xj380_name]=$__xj380_value
        unset "__xj380_env_inherited[$__xj380_name]"
    fi
}

__xj380_env_end()
{
    local __xj380_name
    for __xj380_name in "${!__xj380_env_managed[@]}"; do
        if [[ ! -v __xj380_env_seen[$__xj380_name] ]]; then
            if [[ -v $__xj380_name && ${!__xj380_name} == "${__xj380_env_managed[$__xj380_name]}" ]]; then
                unset "$__xj380_name"
            else
                __xj380_env_override[$__xj380_name]=1
            fi
            unset "__xj380_env_managed[$__xj380_name]"
        fi
    done
    __xj380_env_generation=$__xj380_env_next
}

__xj380_env_refresh()
{
    local __xj380_file __xj380_version __xj380_best=0 __xj380_row __xj380_index
    local -a __xj380_rows=() __xj380_selected=() __xj380_files=()
    if [[ -n ${XJ380_ENV_FILE-} ]]; then
        __xj380_files=("$XJ380_ENV_FILE")
    else
        __xj380_files=("${XJ380_ENV_HOME:-$HOME}/.xj380-env.0" "${XJ380_ENV_HOME:-$HOME}/.xj380-env.1")
    fi
    for __xj380_file in "${__xj380_files[@]}"; do
        [[ -r $__xj380_file ]] || continue
        mapfile -t __xj380_rows < "$__xj380_file" || continue
        (( ${#__xj380_rows[@]} >= 2 )) || continue
        [[ ${__xj380_rows[0]} == '# XJ380 environment 1 '* ]] || continue
        __xj380_version=${__xj380_rows[0]##* }
        [[ $__xj380_version =~ ^[1-9][0-9]{0,17}$ ]] || continue
        [[ ${__xj380_rows[-1]} == "# end $__xj380_version" ]] || continue
        if (( __xj380_version > __xj380_best )); then
            __xj380_best=$__xj380_version
            __xj380_selected=("${__xj380_rows[@]}")
        fi
    done
    (( __xj380_best )) || return 0
    __xj380_env_begin "$__xj380_best" || return 0
    for (( __xj380_index=1; __xj380_index<${#__xj380_selected[@]}-1; ++__xj380_index )); do
        __xj380_row=${__xj380_selected[$__xj380_index]}
        [[ $__xj380_row == *=* ]] || continue
        __xj380_env_set "${__xj380_row%%=*}" "${__xj380_row#*=}"
    done
    __xj380_env_end
    return 0
}

__xj380_env_prompt()
{
    local __xj380_status=$?
    __xj380_env_refresh
    return "$__xj380_status"
}

# Import defaults after capturing provenance; later Linux changes take priority.
__xj380_env_refresh
if [[ $(declare -p PROMPT_COMMAND 2>/dev/null) == 'declare -a '* ]]; then
    PROMPT_COMMAND+=(__xj380_env_prompt)
elif [[ -n ${PROMPT_COMMAND-} ]]; then
    PROMPT_COMMAND=("$PROMPT_COMMAND" __xj380_env_prompt)
else
    PROMPT_COMMAND=(__xj380_env_prompt)
fi
