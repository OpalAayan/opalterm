# Zsh shell integration for opalterm.
# Source in ~/.zshrc:
#   [[ -n "$OPALTERM_INSTALLATION_DIR" ]] && source "$OPALTERM_INSTALLATION_DIR/shell-integration/zsh/opalterm-integration.zsh"

[[ -o interactive ]] || return 0
[[ -n "${OPALTERM_SHELL_INTEGRATION:-}" ]] || return 0
[[ "$OPALTERM_SHELL_INTEGRATION" != *disabled* ]] || return 0
[[ -z "${__OPALTERM_SI_LOADED:-}" ]] || return 0
__OPALTERM_SI_LOADED=1
__OPALTERM_SI_CMD_ACTIVE=0
__OPALTERM_SI_HOST="${HOST:-$(hostname 2>/dev/null || echo localhost)}"

__opalterm_urlencode_pwd() {
  emulate -L zsh
  setopt extendedglob
  local LC_ALL=C str="$PWD" out="" i ch hex
  for (( i = 1; i <= ${#str}; i++ )); do
    ch="${str[$i]}"
    if [[ "$ch" == [A-Za-z0-9._~/-] ]]; then
      out+="$ch"
    else
      printf -v hex '%%%02X' "'$ch"
      out+="$hex"
    fi
  done
  printf '\e]7;file://%s%s\a' "$__OPALTERM_SI_HOST" "$out"
}

__opalterm_precmd() {
  local st=$?
  if (( __OPALTERM_SI_CMD_ACTIVE )); then
    printf '\e]133;D;%d\a' "$st"
    __OPALTERM_SI_CMD_ACTIVE=0
  fi
  printf '\e]133;A\a'
  __opalterm_urlencode_pwd
  if [[ "$OPALTERM_SHELL_INTEGRATION" != *no-title* ]]; then
    print -Pn '\e]2;%~\a'
  fi
  printf '\e]133;B\a'
}

__opalterm_preexec() {
  __OPALTERM_SI_CMD_ACTIVE=1
  printf '\e]133;C\a'
  if [[ "$OPALTERM_SHELL_INTEGRATION" != *no-title* ]]; then
    local cmd="${1%% *}"
    [[ -n "$cmd" ]] && printf '\e]2;%s\a' "$cmd"
  fi
}

autoload -Uz add-zsh-hook
add-zsh-hook precmd __opalterm_precmd
add-zsh-hook preexec __opalterm_preexec
