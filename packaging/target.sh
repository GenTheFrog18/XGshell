# Sourced by the unprivileged package builder and installers.
die() { printf 'XGshell: %s\n' "$*" >&2; exit 1; }
[[ $EUID != 0 ]] || die "Run this as an ordinary user, without sudo."
[[ $(uname -m) == x86_64 ]] || die "Only x86-64 is supported by this candidate."
os_value() { sed -n "s/^$1=//p" /etc/os-release | tr -d "\"'"; }
os=$(os_value ID)
version=$(os_value VERSION_ID)
case "$os:$version" in
    debian:13) target=debian13;;
    ubuntu:24.04) target=ubuntu2404;;
    linuxmint:22|linuxmint:22.*) target=mint22;;
    arch:*) target=arch;;
    cachyos:*) target=cachyos;;
    *) die "Unsupported OS. See INSTALL.md for the target matrix.";;
esac
case ${role:-} in
    client) exe=/usr/bin/xgshell; client=ON; server=OFF;;
    server) exe=/usr/libexec/xgshell-server; client=OFF; server=ON;;
    *) die "Expected role client or server.";;
esac
name=xgshell-$role
if [[ $target == arch || $target == cachyos ]]; then
    family=arch
    command -v pacman >/dev/null || die "pacman is required."
    build=(base-devel cmake ninja)
    runtime=(glibc gcc-libs libpulse opus lz4 zstd libjpeg-turbo)
    if [[ $role == client ]]; then
        runtime+=(qt6-base qt6-wayland mesa libglvnd openssh)
    else
        runtime+=(libx11 libxcomposite libxdamage libxfixes libxrender libxext libxtst xorg-server-xvfb openbox xorg-xauth)
    fi
else
    family=deb
    command -v apt-get >/dev/null || die "APT is required."
    [[ $(dpkg --print-architecture) == amd64 ]] || die "Expected an amd64 userland."
    jpeg=libjpeg-turbo8-dev
    [[ $target != debian13 ]] || jpeg=libjpeg62-turbo-dev
    build=(build-essential cmake ninja-build liblz4-dev libzstd-dev "$jpeg")
    runtime=(libpulse0 libopus0)
    if [[ $role == client ]]; then
        build+=(qt6-base-dev libqt6opengl6-dev)
        runtime+=(openssh-client qt6-qpa-plugins qt6-wayland libgl1-mesa-dri libxcb-cursor0)
    else
        build+=(libx11-dev libxcomposite-dev libxdamage-dev libxfixes-dev libxrender-dev libxext-dev libxtst-dev)
        runtime+=(xvfb openbox xauth)
    fi
fi
