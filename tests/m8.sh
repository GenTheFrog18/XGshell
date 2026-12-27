#!/usr/bin/env bash
set -eu
client=$1
server=$2
runtime=$(mktemp -d)
trap 'rmdir "$runtime"' EXIT
export XDG_RUNTIME_DIR=$runtime
unset DISPLAY WAYLAND_DISPLAY
"$client" --version | grep '^XGshell client 1.0.0-rc1+'
"$server" --version | grep '^XGshell server 1.0.0-rc1+'
"$client" --help | grep 'default: lossless'
"$client" list | grep 'No responding sessions'
"$client" check '-bad' && exit 1 || test $? = 2
"$client" stats && exit 1 || test $? = 1
"$server" --check-v1 | head -1 | grep '^XG1 '
