#!/bin/sh
# Create or attach the `ai-main` tmux session used to host an AI CLI and,
# later, to be driven by the device UI via `tmux send-keys` / `capture-pane`.
#
#   ./tmux_ai_test.sh            # create/attach ai-main, cwd = smoke dir
#   ./tmux_ai_test.sh codex      # same, but auto-launch `codex` on create
#   ./tmux_ai_test.sh claude     # same, but auto-launch `claude` on create
set -eu

SESSION=ai-main
AGENT="${1:-}"
SMOKE="${SMOKE_DIR:-$HOME/ai-device-test/smoke}"

if ! command -v tmux >/dev/null 2>&1; then
  echo "tmux not installed — run ./setup_base.sh first" >&2
  exit 1
fi

mkdir -p "$SMOKE"
if [ ! -d "$SMOKE/.git" ]; then
  git -C "$SMOKE" init -q
  cat >"$SMOKE/hello.py" <<'PY'
def greet(name):
    return f"Hello, {name}"

if __name__ == "__main__":
    print(greet("Pi"))
PY
  git -C "$SMOKE" add -A && git -C "$SMOKE" commit -qm "smoke fixture" || true
fi

if tmux has-session -t "$SESSION" 2>/dev/null; then
  echo "attaching existing session '$SESSION'"
else
  echo "creating session '$SESSION' (cwd: $SMOKE)"
  tmux new-session -d -s "$SESSION" -c "$SMOKE"
  case "$AGENT" in
    codex)  tmux send-keys -t "$SESSION" 'unset OPENAI_API_KEY; codex' C-m ;;
    claude) tmux send-keys -t "$SESSION" 'unset ANTHROPIC_API_KEY; claude' C-m ;;
    "")     : ;;
    *)      echo "unknown agent '$AGENT' (use: codex | claude)" >&2 ;;
  esac
fi

# Headless callers (the future device UI) set NO_ATTACH=1 and drive the
# session with send-keys / capture-pane instead of attaching a terminal.
[ "${NO_ATTACH:-0}" = "1" ] && exit 0
exec tmux attach -t "$SESSION"
