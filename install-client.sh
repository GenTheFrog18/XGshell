#!/usr/bin/env bash
set -eu
exec "$(dirname -- "$0")/packaging/install.sh" client "$@"
