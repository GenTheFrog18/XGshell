#!/usr/bin/env bash
set -euo pipefail
PATH=/usr/bin:/bin:/usr/sbin:/sbin
export PATH
role=$1
shift
root=$(cd -- "$(dirname -- "$0")/.." && pwd -P)
source "$root/packaging/target.sh"
yes=false
case "$*" in
    "") ;;
    --yes) yes=true;;
    *) die "Usage: install-$role.sh [--yes]";;
esac
command -v sudo >/dev/null || die "Ask your administrator to provide sudo or use native packages."
free=$(df -Pk /tmp | awk 'END{print $4}')
[[ $free =~ ^[0-9]+$ && $free -ge 3145728 ]] || die "Provide at least 3 GiB free in /tmp."
for path in "/usr/local/bin/${exe##*/}" "/usr/local/libexec/${exe##*/}"; do
    [[ ! -e $path && ! -L $path ]] || die "Resolve manual installation at $path first."
done
if [[ -L $exe ]]; then die "Resolve symlink at $exe first."; fi
if [[ -e $exe ]]; then
    if [[ $family == deb ]]; then
        dpkg-query -L "$name" | grep -Fx "$exe" >/dev/null || die "Unmanaged $exe. Back up and remove manually."
    else
        [[ $(pacman -Qoq "$exe") == "$name" ]] || die "Unmanaged $exe. Back up and remove manually."
    fi
fi
if [[ $role == server && ! -x /usr/sbin/sshd && ! -x /usr/bin/sshd ]]; then
    echo "SSH server absent. See INSTALL.md for separate administrator installation and service consent."
fi
echo "Target $target, $name at $exe. Stop all sessions on this host first."
echo "Install build and runtime dependencies: ${build[*]} ${runtime[*]}"
echo "Build locally without root, then install the new native package. No SSH service changes requested."
if [[ $family == arch && $role == client && ! -x /usr/bin/ssh ]]; then
    die "Arch bundles sshd with ssh. Review and install openssh separately before continuing."
fi
if [[ $family == arch ]]; then
    echo "Requires an up-to-date system. Cancel and complete a full upgrade separately if necessary."
fi
if ! $yes; then
    read -r -p 'Install dependencies and package with sudo? [y/N] ' answer || die "Cancelled."
    [[ $answer == y || $answer == Y ]] || die "Cancelled."
fi
# No privilege is required to build or to inspect the source.
if [[ $family == deb ]]; then
    sudo apt-get update --error-on=any
    sudo apt-get install -y --no-remove --no-install-recommends "${build[@]}" "${runtime[@]}"
else
    # Do not refresh sync DBs in isolation, replace conflicting providers or select removals.
    opts=()
    if $yes; then opts=(--noconfirm); fi
    sudo pacman -S --needed "${opts[@]}" "${build[@]}" "${runtime[@]}"
fi
dest=$(mktemp -d "$HOME/xgshell-packages.XXXXXXXX")
echo "Keeping the native package for rollback in $dest"
"$root/packaging/build.sh" "$role" "$dest"
files=("$dest"/"$name"*)
[[ ${#files[@]} == 1 && -f ${files[0]} && ! -L ${files[0]} ]] || die "Missing or ambiguous package."
pkg=${files[0]}
if [[ $family == deb ]]; then
    [[ $(dpkg-deb -f "$pkg" Package) == "$name" ]] || die "Unexpected package."
    sudo apt-get install --no-remove --no-install-recommends -y "$pkg"
else
    [[ $(pacman -Qqp "$pkg") == "$name" ]] || die "Unexpected package."
    sudo pacman -U "${opts[@]}" "$pkg"
fi
if [[ -f $root/REVISION ]]; then rev=$(cat "$root/REVISION"); else rev=$(git -C "$root" rev-parse HEAD); fi
[[ $("$exe" --version) == "XGshell $role 1.0.0-rc1+$rev" ]] || die "Installed revision mismatch."
if [[ $role == client ]]; then
    "$exe" --help >/dev/null
    echo 'Next: xgshell check DEST from your desktop.'
else
    "$exe" --check-v1 | head -n1 | grep -E '^XG1 .* 1111[01]1$' || die "Check server runtime dependencies."
fi
"$exe" --version
