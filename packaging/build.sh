#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C
role=${1:-}
root=$(cd -- "$(dirname -- "$0")/.." && pwd -P)
source "$root/packaging/target.sh"
out=${2:?Supply a new output directory}
mkdir -p -- "$out"
out=$(cd -- "$out" && pwd -P)
if [[ -f $root/REVISION ]]; then
    revision=$(cat "$root/REVISION")
else
    [[ -z $(git -C "$root" status --porcelain) ]] || die "Package from a clean checkout."
    revision=$(git -C "$root" rev-parse HEAD)
fi
[[ $revision =~ ^[0-9a-f]{40}$ ]] || die "Invalid source revision."
stamp=${XGSHELL_SERIAL:-$(date -u +%Y%m%d%H%M%S)}
[[ $stamp =~ ^[0-9]{14}$ ]] || die "Invalid package serial."
work=$(mktemp -d /tmp/xgshell-build.XXXXXXXX)
trap 'rm -r -- "$work"' EXIT
cd "$work"
# Never inherit per-machine tuning or compiler injection from a shell profile.
unset CFLAGS CXXFLAGS LDFLAGS CPPFLAGS CMAKE_TOOLCHAIN_FILE
export CXX=/usr/bin/g++
[[ -x $CXX ]] || die "Install the distribution C++ compiler."
cmake -S "$root" -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr \
    -DCMAKE_INSTALL_LIBEXECDIR=libexec -DCMAKE_INSTALL_BINDIR=bin -DBUILD_TESTING=OFF \
    -DXGSHELL_CLIENT="$client" -DXGSHELL_SERVER="$server" -DXGSHELL_PACKAGE=ON \
    -DXGSHELL_REVISION="$revision" -DCMAKE_CXX_FLAGS="-march=x86-64 -mtune=generic" \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake --build build --parallel "${XGSHELL_JOBS:-2}"
DESTDIR="$work/stage" cmake --install build
bin=stage$exe
[[ $("$bin" --version) == "XGshell $role 1.0.0-rc1+$revision" ]] || die "Staged version mismatch."
readelf -hW "$bin" | grep 'DYN'
readelf -lW "$bin" | grep GNU_RELRO
readelf -dW "$bin" | grep BIND_NOW
if readelf -dW "$bin" | grep -E 'RPATH|RUNPATH'; then die "Unexpected loader path"; fi
if readelf -rW "$bin" | grep COPY | grep -E 'Qt|_Z.*Q'; then die "Qt copy relocation"; fi
ldd "$bin" > deps
cat deps
if grep -q 'not found' deps; then die "Missing library"; fi
for lib in liblz4 libzstd libjpeg; do grep -q "$lib" deps || die "Missing codec $lib"; done
if [[ $role == server ]] && grep -E 'lib(Qt|GL|OpenGL)' deps; then die "Unexpected GUI dependency"; fi
readelf --version-info "$bin"
ninja -C build -t commands | tail -2
ver="1.0.0rc1.r$stamp.g${revision:0:8}.$target"
if [[ $family == deb ]]; then
    mkdir debian stage/DEBIAN
    printf 'Source: %s\n\nPackage: %s\nArchitecture: amd64\n' "$name" "$name" > debian/control
    shlibs=$(dpkg-shlibdeps -O "$bin")
    [[ $shlibs == shlibs:Depends=* ]] || die "Cannot resolve linked libraries"
    pkgver="${ver/0rc1/0~rc1}-1"
    cat > stage/DEBIAN/control <<META
Package: $name
Version: $pkgver
Architecture: amd64
Maintainer: XGshell internal builds <build@localhost.invalid>
Section: x11
Priority: optional
Depends: ${shlibs#*=}, $(IFS=,; echo "${runtime[*]}")
Description: XGshell remote application $role
 Internal candidate built from $revision.
META
    for script in preinst prerm; do
        install -m755 "$root/packaging/guard" "stage/DEBIAN/$script"
    done
    cat >> stage/DEBIAN/preinst <<META
for path in /usr/local/bin/${exe##*/} /usr/local/libexec/${exe##*/}; do
    if [ -e "\$path" ] || [ -L "\$path" ]; then block "Resolve manual installation at \$path first."; fi
done
if [ -L $exe ] || { [ -e $exe ] && ! dpkg-query -L $name 2>/dev/null | grep -Fxq $exe; }; then
    block "Back up and remove the unmanaged $exe first."
fi
META
    file="${name}_${pkgver}_amd64.deb"
    dpkg-deb --root-owner-group --build stage "$file"
    dpkg-deb --info "$file"
    dpkg-deb --contents "$file"
else
    install -Dm755 "$root/packaging/guard" "stage/usr/lib/$name/quiescent"
    mkdir -p stage/usr/share/libalpm/hooks
    cat > "stage/usr/share/libalpm/hooks/00-$name.hook" <<META
[Trigger]
Operation = Upgrade
Operation = Remove
Type = Package
Target = $name
[Action]
Description = Checking XGshell sessions
When = PreTransaction
Exec = /usr/lib/$name/quiescent
AbortOnFail
META
    tar -C stage -cf payload.tar usr
    cat > PKGBUILD <<META
pkgname=$name
pkgver=$ver
pkgrel=1
arch=(x86_64)
pkgdesc='XGshell remote application $role ($revision)'
depends=(${runtime[*]})
options=('!debug' '!strip')
source=(payload.tar)
sha256sums=('$(sha256sum payload.tar | cut -d' ' -f1)')
package() {
    cp -a "\$srcdir/usr" "\$pkgdir/"
}
META
    PKGEXT=.pkg.tar.zst makepkg --clean --noconfirm
    file="$name-$ver-1-x86_64.pkg.tar.zst"
    pacman -Qip "$file"
    pacman -Qlp "$file"
fi
[[ ! -e $out/$file && ! -L $out/$file ]] || die "Existing output. Choose a new build serial."
install -m644 "$file" "$out/$file"
sha256sum "$out/$file"
