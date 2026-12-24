#!/bin/sh
# Focused automated regression tests for display startup, SDL clipboard yank
# behavior and kill-ring rotation.

set -eu

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
QE=${QE:-"$script_dir/../qe"}

if [ ! -x "$QE" ]; then
    echo "qe executable not found: $QE" >&2
    exit 1
fi

tmpdir=$(mktemp -d "${TMPDIR:-/tmp}/qe-regress.XXXXXX")
cleanup() {
    rm -rf "$tmpdir"
}
trap cleanup 0 1 2 15

# Exercise the installed editor without inheriting a desktop or user config.
unset QE_DISPLAY DISPLAY WAYLAND_DISPLAY SDL_VIDEODRIVER
export HOME="$tmpdir" SDL_VIDEO_DRIVER=nonexistent
run_qe() {
    if command -v timeout >/dev/null 2>&1; then
        timeout -s KILL 5 "$QE" -q "$@" +eval 'exit_qemacs(1)'
    else
        "$QE" -q "$@" +eval 'exit_qemacs(1)'
    fi
}

check_failure() {
    status=0
    # Bound output even on systems without timeout if a broken driver loops.
    (ulimit -f 128; run_qe "$@") </dev/null >"$tmpdir/out" 2>"$tmpdir/err" || status=$?
    if [ "$status" != 1 ] || [ "$(grep -c '^SDL_Init:' "$tmpdir/err")" != 1 ]; then
        echo "Expected one failed SDL startup, got exit status $status" >&2
        head -n 5 "$tmpdir/err" >&2
        exit 1
    fi
}

check_failure --display-driver sdl
QE_DISPLAY=sdl check_failure
# Automatic probing may still fall back to the terminal.
run_qe </dev/null >"$tmpdir/out" 2>"$tmpdir/err"

export SDL_VIDEO_DRIVER=dummy
run_sdl_macro() {
    run_qe --display-driver sdl --sdl-geometry 320x200 "$1" \
        +eval "define_kbd_macro(\"testkeys\",\"$2\",\"\")" +eval 'testkeys()'
    cmp "$1" "$tmpdir/expected"
}

# M-y must rotate the ring without importing the clipboard again.
printf 'aba' > "$tmpdir/expected"
run_sdl_macro "$tmpdir/yank-pop.txt" \
    'a C-a C-SPC C-e M-w b C-b C-SPC C-e M-w C-e C-y M-y C-x C-s'

# Yank twice so the original, unchanged file cannot pass.
printf 'left\000right' > "$tmpdir/nul.txt"
cat "$tmpdir/nul.txt" "$tmpdir/nul.txt" > "$tmpdir/expected"
run_sdl_macro "$tmpdir/nul.txt" 'C-a C-SPC C-e C-w C-y C-y C-x C-s'

echo "test-regressions: all tests passed"
