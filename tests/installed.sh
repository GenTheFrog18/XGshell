#!/usr/bin/env bash
# Run without a display on an isolated host after installing just one role.
set -eu
unset DISPLAY WAYLAND_DISPLAY
case "$1" in
    server) binary=/usr/libexec/xgshell-server
        "$binary" --check-v1 | head -1 | grep -E '^XG1 .* 1111[01]1$'
        if ldd "$binary" | grep -E 'lib(Qt|GL|OpenGL)'; then exit 1; fi;;
    client) binary=/usr/bin/xgshell
        "$binary" list
        "$binary" --help | grep -E 'lossless|default: off'
        "$binary" check --bad && exit 1 || test $? = 2
        "$binary" stats && exit 1 || test $? = 1;;
    *) exit 2;;
esac
"$binary" --version | grep -F "XGshell $1 1.0.0-rc1+$2"
test ! -u "$binary" && test ! -g "$binary"
ldd "$binary"
if ldd "$binary" | grep 'not found'; then exit 1; fi
