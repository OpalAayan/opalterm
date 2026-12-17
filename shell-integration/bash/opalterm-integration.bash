# Bash shell integration for opalterm.
# Source in ~/.bashrc:
#   [[ -n "$OPALTERM_INSTALLATION_DIR" ]] && source "$OPALTERM_INSTALLATION_DIR/shell-integration/bash/opalterm-integration.bash"

[[ $- == *i* ]] || return 0
[[ -n "${OPALTERM_SHELL_INTEGRATION:-}" ]] || return 0
[[ "$OPALTERM_SHELL_INTEGRATION" != *disabled* ]] || return 0
[[ -z "${__OPALTERM_SI_LOADED:-}" ]] || return 0
__OPALTERM_SI_LOADED=1
__OPALTERM_SI_CMD_ACTIVE=0
__OPALTERM_SI_HOST="${HOSTNAME:-$(hostname 2>/dev/null || echo localhost)}"

__opalterm_osc7() {
  local LC_ALL=C str="$PWD" out="" i ch hex
  for (( i = 0; i < ${#str}; i++ )); do
    ch="${str:i:1}"
    case "$ch" in
      [A-Za-z0-9._~/-]) out+="$ch" ;;
      *) printf -v hex '%%%02X' "'$ch"; out+="$hex" ;;
    esac
  done
  printf '\e]7;file://%s%s\a' "$__OPALTERM_SI_HOST" "$out"
}

__opalterm_prompt_cmd() {
  local st=$?
  if [[ "$__OPALTERM_SI_CMD_ACTIVE" -eq 1 ]]; then
    printf '\e]133;D;%d\a' "$st"
    __OPALTERM_SI_CMD_ACTIVE=0
  fi
  printf '\e]133;A\a'
  __opalterm_osc7
  if [[ "$OPALTERM_SHELL_INTEGRATION" != *no-title* ]]; then
    local short="${PWD/#$HOME/\~}"
    printf '\e]2;%s\a' "$short"
  fi
  printf '\e]133;B\a'
}

__opalterm_preexec() {
  [[ -n "${COMP_LINE:-}" ]] && return
  if [[ "$BASH_COMMAND" != "__opalterm_prompt_cmd" ]]; then
    if [[ "$__OPALTERM_SI_CMD_ACTIVE" -eq 0 ]]; then
      __OPALTERM_SI_CMD_ACTIVE=1
      printf '\e]133;C\a'
      if [[ "$OPALTERM_SHELL_INTEGRATION" != *no-title* ]]; then
        local cmd="${BASH_COMMAND%% *}"
        [[ -n "$cmd" ]] && printf '\e]2;%s\a' "$cmd"
      fi
    fi
  fi
}

trap '__opalterm_preexec' DEBUG
if [[ ";${PROMPT_COMMAND:-};" != *";__opalterm_prompt_cmd;"* ]]; then
  PROMPT_COMMAND="__opalterm_prompt_cmd${PROMPT_COMMAND:+;$PROMPT_COMMAND}"
fi
