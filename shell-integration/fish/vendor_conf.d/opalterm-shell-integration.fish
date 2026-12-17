# Automatic fish shell integration for opalterm (loaded via XDG_DATA_DIRS).

# Remove opalterm's injected XDG_DATA_DIRS entry so launched compositors stay clean.
if set -q OPALTERM_INJECTED_XDG_DIR
    set -l _opal_xdg
    if set -q XDG_DATA_DIRS[1]
        for _p in (string split ':' -- $XDG_DATA_DIRS)
            if test -n "$_p"; and test "$_p" != "$OPALTERM_INJECTED_XDG_DIR"
                set -a _opal_xdg "$_p"
            end
        end
    end
    if test (count $_opal_xdg) -gt 0
        set -gx XDG_DATA_DIRS (string join ':' -- $_opal_xdg)
    else
        set -e XDG_DATA_DIRS
    end
    set -e OPALTERM_INJECTED_XDG_DIR
end

if status is-interactive; and set -q OPALTERM_SHELL_INTEGRATION; and not string match -q '*disabled*' -- "$OPALTERM_SHELL_INTEGRATION"; and not set -q __opalterm_si_loaded
    set -g __opalterm_si_loaded 1
    set -g __opalterm_si_cmd_active 0
    set -g __opalterm_si_last_status 0
    set -g __opalterm_si_host "$hostname"
    if test -z "$__opalterm_si_host"
        set -g __opalterm_si_host localhost
    end

    function __opalterm_emit_osc7
        set -l encoded (string escape --style=url -- "$PWD" | string replace -a '%2F' '/')
        printf '\e]7;file://%s%s\a' "$__opalterm_si_host" "$encoded"
    end

    function __opalterm_on_prompt --on-event fish_prompt
        if test "$__opalterm_si_cmd_active" = "1"
            printf '\e]133;D;%s\a' "$__opalterm_si_last_status"
            set -g __opalterm_si_cmd_active 0
        end
        printf '\e]133;A\a'
        __opalterm_emit_osc7
        if not string match -q '*no-title*' -- "$OPALTERM_SHELL_INTEGRATION"
            printf '\e]2;%s\a' (prompt_pwd)
        end
        printf '\e]133;B\a'
    end

    function __opalterm_on_preexec --on-event fish_preexec
        set -g __opalterm_si_cmd_active 1
        printf '\e]133;C\a'
        if not string match -q '*no-title*' -- "$OPALTERM_SHELL_INTEGRATION"
            set -l _trimmed (string trim -- "$argv[1]")
            if test -n "$_trimmed"
                set -l cmd (string split -m 1 ' ' -- "$_trimmed")[1]
                if test -n "$cmd"
                    printf '\e]2;%s\a' "$cmd"
                end
            end
        end
    end

    function __opalterm_on_postexec --on-event fish_postexec
        set -g __opalterm_si_last_status $status
    end

    function __opalterm_on_cancel --on-event fish_cancel
        set -g __opalterm_si_cmd_active 0
        printf '\e]133;D;130\a'
    end
end
