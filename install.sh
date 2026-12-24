#!/usr/bin/env bash
# Acorn install.
#
#   ./install.sh                 install to ~/.local (no sudo)
#   ./install.sh --release   build an optimised copy in build-release/, install that
#   ./install.sh --system        install to /usr/local (sudo)
#   ./install.sh --prefix DIR    install to DIR
#   ./install.sh --build         run ./build.sh first
#
# Installs the binary, the engine plugins (lib/acorn/engines), the .desktop file, the scalable + symbolic hicolor icons,
# and share/acorn/install-manifest.txt listing every path written, which
# uninstall.sh removes exactly. sudo is used only if the prefix isn't writable.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")"

# --release (see above) may go anywhere on the line: note it, drop it from the
# options the rest of this script reads.
RELEASE=0
BUILD_TREE=build
rel_args=()
for a in "$@"; do
    if [ "$a" = --release ]; then RELEASE=1; BUILD_TREE=build-release; else rel_args+=("$a"); fi
done
set -- ${rel_args[@]+"${rel_args[@]}"}

# A build-release/ made in another folder (the project moved) makes CMake refuse.
# It is only a build folder: start it fresh.
if [ "$RELEASE" = 1 ] && [ -f build-release/CMakeCache.txt ]; then
    was="$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' build-release/CMakeCache.txt)"
    if [ "$(realpath -m "$was")" != "$(realpath .)" ]; then
        echo "build-release/ was made for $was -- starting it fresh"
        rm -rf build-release
    fi
fi

APP=acorn
APP_ID=io.github.scott8420.Acorn
PREFIX="$HOME/.local"
DO_BUILD=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --system) PREFIX=/usr/local ;;
        --prefix) shift; PREFIX="${1:?--prefix needs a directory}" ;;
        --build)  DO_BUILD=1 ;;
        -h|--help) sed -n '2,13p' "$0"; exit 0 ;;
        *) echo "install.sh: unknown option: $1" >&2; exit 2 ;;
    esac
    shift
done

if [ "$RELEASE" = 1 ]; then
    [ "${SKIP_DEPS:-0}" = 1 ] || ./build.sh --deps
    cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release
    cmake --build build-release --target acorn -j"$(nproc)"
else
    [[ $DO_BUILD -eq 1 ]] && ./build.sh
fi

if [[ ! -x $BUILD_TREE/$APP ]]; then
    echo "install.sh: $BUILD_TREE/$APP not found -- run ./build.sh (or pass --build)" >&2
    exit 1
fi

SUDO=()
probe="$PREFIX"
while [[ ! -e "$probe" ]]; do probe="$(dirname "$probe")"; done
if [[ ! -w "$probe" ]]; then SUDO=(sudo); fi

BINDIR="$PREFIX/bin"
APPDIR="$PREFIX/share/applications"
ICONDIR="$PREFIX/share/icons/hicolor"
SHAREDIR="$PREFIX/share/$APP"
ENGINEDIR="$PREFIX/lib/$APP/engines"
MANIFEST="$SHAREDIR/install-manifest.txt"

written=()
put() {  # put SRC DEST MODE
    "${SUDO[@]}" install -D -m "$3" "$1" "$2"
    written+=("$2")
}

tmp_desktop="$(mktemp)"
trap 'rm -f "$tmp_desktop"' EXIT
sed "s|@BINDIR@|$BINDIR|g" "data/$APP_ID.desktop.in" > "$tmp_desktop"

put "$BUILD_TREE/$APP"                                       "$BINDIR/$APP"                                         755
put "$tmp_desktop"                                     "$APPDIR/$APP_ID.desktop"                              644
put "data/$APP_ID.svg"                                 "$ICONDIR/scalable/apps/$APP_ID.svg"                   644
put "resources/icons/scalable/apps/$APP-logo-symbolic.svg" "$ICONDIR/symbolic/apps/$APP_ID-symbolic.svg"      644

# Engine plugins (s002): whatever engines this build produced. The app finds
# them at <bin>/../lib/acorn/engines; a missing engine just isn't listed.
shopt -s nullglob
engines=($BUILD_TREE/engines/acorn-engine-*.so)
shopt -u nullglob
[[ ${#engines[@]} -eq 0 ]] && echo "  note: no engine plugins in $BUILD_TREE/engines -- Acorn will list no engines"
for so in "${engines[@]}"; do
    put "$so" "$ENGINEDIR/$(basename "$so")" 755
done

manifest_tmp="$(mktemp)"
printf '%s\n' "${written[@]}" "$MANIFEST" > "$manifest_tmp"
"${SUDO[@]}" install -D -m 644 "$manifest_tmp" "$MANIFEST"
rm -f "$manifest_tmp"

command -v gtk-update-icon-cache   >/dev/null && "${SUDO[@]}" gtk-update-icon-cache -q -t -f "$ICONDIR" || true
command -v update-desktop-database >/dev/null && "${SUDO[@]}" update-desktop-database -q "$APPDIR" || true

echo "Installed Acorn to $PREFIX"
echo "  manifest: $MANIFEST"
case ":$PATH:" in *":$BINDIR:"*) ;; *) echo "  note: $BINDIR is not on your PATH" ;; esac
