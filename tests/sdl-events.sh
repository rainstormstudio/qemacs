#!/bin/sh
# Small regression test for QEmacs SDL3 event handling.
#
# Usage: tests/sdl-events.sh [path/to/qe]
#
# Runs QEmacs with SDL_VIDEO_DRIVER=dummy and uses LD_PRELOAD from
# tests/sdl-events.c to inject real SDL events.  Only temporary files are
# created; no build files in the source tree are touched.

set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
QE=${1:-${QE:-$ROOT/qe}}
CC=${CC:-cc}
export PKG_CONFIG_PATH="$HOME/.local/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"

if [ ! -x "$QE" ]; then
    echo "qe binary not found: $QE" >&2
    exit 2
fi
case "$QE" in
    /*) ;;
    *) QE=$(cd "$(dirname "$QE")" && pwd)/$(basename "$QE") ;;
esac

TMP=$(mktemp -d "${TMPDIR:-/tmp}/qe-sdl-events.XXXXXX") || exit 2
trap 'rm -rf "$TMP"' EXIT HUP INT TERM

SDL_CFLAGS=${SDL_CFLAGS-$(pkg-config --cflags sdl3)}
SDL_LIBS=${SDL_LIBS-$(pkg-config --libs sdl3)}
SO="$TMP/sdl-events.so"

if ! $CC -shared -fPIC -O2 -Wall $SDL_CFLAGS \
        "$ROOT/tests/sdl-events.c" -o "$SO" $SDL_LIBS -ldl; then
    echo "failed to build SDL event injection helper" >&2
    exit 2
fi

PASS=0
FAIL=0

pass() {
    PASS=$((PASS + 1))
    echo "PASS: $1"
}

fail() {
    FAIL=$((FAIL + 1))
    echo "FAIL: $1: $2"
}

# run_case NAME SCENARIO [args for qe...]
# Creates $TMP/NAME, runs qe there and stores out.log/err.log/code.
run_case() {
    name=$1
    scen=$2
    shift 2
    dir="$TMP/$name"
    mkdir -p "$dir" || return 1
    (
        cd "$dir" && \
        timeout -s KILL 15 env \
            HOME="$dir" SDL_VIDEO_DRIVER=dummy \
            SDL_EVENTS_SCENARIO="$scen" \
            LD_PRELOAD="$SO" \
            "$QE" -q --display-driver sdl --sdl-geometry 500x300 "$@" \
            >out.log 2>err.log
    )
    echo $? > "$dir/code"
}

check_code() {
    name=$1
    code=$(cat "$TMP/$name/code")
    if [ "$code" -ne 0 ]; then
        fail "$name" "qe exited with status $code (expected 0)"
        return 1
    fi
    return 0
}

check_file() {
    name=$1
    file=$2
    expected=$3
    printf '%s' "$expected" > "$TMP/$name/expected"
    if ! cmp -s "$TMP/$name/$file" "$TMP/$name/expected"; then
        fail "$name" "unexpected contents of $file: $(tr '\n' '|' < "$TMP/$name/$file" | cut -c1-160)"
        return 1
    fi
    return 0
}

# Print the summary field from a marker line:
# marker_field NAME MARKER FIELD
marker_field() {
    name=$1
    marker=$2
    field=$3
    awk -v m="$marker" -v f="$field" '
        $1 == "sdl-events:" && $2 == "marker" && $3 == m {
            for (i = 4; i <= NF; i++) {
                split($i, kv, "=")
                if (kv[1] == f) { print kv[2]; exit }
            }
        }
    ' "$TMP/$name/err.log"
}

# --- shifted Meta keys ----------------------------------------------------
# Real SDL3 key events carry the base keycode and the modifier mask.
# M-< = Alt+Shift+comma, M-> = Alt+Shift+period, M-% = Alt+Shift+5.
test_home() {
    name=home
    dir="$TMP/$name"
    mkdir -p "$dir"
    printf 'first\nsecond\nthird\n' > "$dir/f"
    # Start on line 3 so M-< actually has to move point.
    run_case "$name" home +3 f
    check_code "$name" || return
    check_file "$name" f 'xfirst
second
third
' && pass "$name"
}

test_end() {
    name=end
    dir="$TMP/$name"
    mkdir -p "$dir"
    printf 'first\nsecond\nthird\n' > "$dir/f"
    run_case "$name" end f
    check_code "$name" || return
    check_file "$name" f 'first
second
third
x' && pass "$name"
}

test_query() {
    name=query
    dir="$TMP/$name"
    mkdir -p "$dir"
    printf 'foo foo\nbar\n' > "$dir/f"
    run_case "$name" query f
    check_code "$name" || return
    check_file "$name" f 'bar bar
bar
' && pass "$name"
}

# --- C-_ undo ------------------------------------------------------------
# On a US layout SDL reports key=minus with Ctrl+Shift for C-_.
test_undo() {
    name=undo
    dir="$TMP/$name"
    mkdir -p "$dir"
    printf 'abc\n' > "$dir/f"
    run_case "$name" undo f
    check_code "$name" || return
    check_file "$name" f 'abc
' && pass "$name"
}

# --- mouse wheel accumulation -------------------------------------------
# -0.5 + -0.5 + -3.0 must produce four scroll-down steps (4 lines).
test_wheel() {
    name=$1
    dir="$TMP/$name"
    mkdir -p "$dir"
    awk 'BEGIN { for (i = 0; i < 100; i++) printf "L%d\n", i }' > "$dir/f"
    run_case "$name" "$name" f
    check_code "$name" || return
    got=$(sed -n '5p' "$dir/f")
    if [ "$got" = "xL4" ]; then
        pass "$name"
    else
        fail "$name" "line 5 is '$got', expected 'xL4' (wheel did not accumulate -0.5,-0.5,-3.0 to 4 steps)"
    fi
}

# --- pending non-actionable events should not abort a search ------------
test_pending() {
    name=pending
    dir="$TMP/$name"
    mkdir -p "$dir"
    # >4MB of non-matching lines, then the match near the end.  isearch
    # checks pending input at each megabyte boundary.
    awk 'BEGIN {
        line = ""
        for (i = 0; i < 78; i++) line = line "a"
        for (i = 0; i < 120000; i++) print line
        print "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaz"
    }' > "$dir/f"
    run_case "$name" pending f
    check_code "$name" || return
    tail=$(tail -c 3 "$dir/f")
    if [ "$tail" = "zx" ]; then
        pass "$name"
    else
        fail "$name" "search did not reach the match (last bytes are '$(tail -c 20 "$dir/f" | tr '\n' '|')')"
    fi
}

# --- renderer reset events ----------------------------------------------
test_reset_target() {
    name=reset-target
    dir="$TMP/$name"
    mkdir -p "$dir"
    printf 'hello\n' > "$dir/f"
    run_case "$name" reset-target f
    check_code "$name" || return
    before=$(marker_field "$name" before-reset presents)
    after=$(marker_field "$name" after-reset presents)
    if [ -n "$before" ] && [ -n "$after" ] && [ "$after" -gt "$before" ]; then
        pass "$name"
    else
        fail "$name" "render target reset did not trigger a redraw (presents $before -> $after)"
    fi
}

test_reset_device() {
    name=$1
    dir="$TMP/$name"
    mkdir -p "$dir"
    printf 'hello\n' > "$dir/f"
    run_case "$name" "$name" f
    check_code "$name" || return
    tb=$(marker_field "$name" before-reset textures)
    ta=$(marker_field "$name" after-reset textures)
    pb=$(marker_field "$name" before-reset presents)
    pa=$(marker_field "$name" after-reset presents)
    if [ -n "$tb" ] && [ -n "$ta" ] && [ "$ta" -gt "$tb" ] \
    && [ -n "$pb" ] && [ -n "$pa" ] && [ "$pa" -gt "$pb" ]; then
        pass "$name"
    else
        fail "$name" "render device reset did not recreate texture and redraw (textures $tb -> $ta, presents $pb -> $pa)"
    fi
}

# --- failed resize must preserve the old surface/texture -----------------
test_fail_resize() {
    name=fail-resize
    dir="$TMP/$name"
    mkdir -p "$dir"
    printf 'hello\n' > "$dir/f"
    run_case "$name" fail-resize f
    check_code "$name" || return
    db=$(marker_field "$name" before-resize destroys)
    da=$(marker_field "$name" after-resize destroys)
    pb=$(marker_field "$name" after-resize presents)
    pa=$(marker_field "$name" after-refresh presents)
    if [ -n "$db" ] && [ -n "$da" ] && [ "$da" -eq "$db" ] \
    && [ -n "$pb" ] && [ -n "$pa" ] && [ "$pa" -gt "$pb" ]; then
        pass "$name"
    else
        fail "$name" "failed resize lost old texture or stopped rendering (destroys $db -> $da, presents $pb -> $pa)"
    fi
}

test_home
test_end
test_query
test_undo
test_wheel wheel
test_wheel wheel-natural
test_pending
test_reset_target
test_reset_device reset-device
test_reset_device lost-device
test_fail_resize

echo "sdl-events: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
