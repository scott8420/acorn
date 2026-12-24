#!/usr/bin/env bash
# Acorn build.
#   Fedora: sudo dnf install gtkmm4.0-devel spdlog-devel libsecret-devel cmake gcc-c++ ninja-build sqlite-devel \
#           mariadb-connector-c-devel libpq-devel freetds-devel   (each engine is optional)
#   Ubuntu: sudo apt install libgtkmm-4.0-dev libspdlog-dev libsecret-1-dev cmake g++ ninja-build libsqlite3-dev \
#           libmariadb-dev libpq-dev freetds-dev
#   DuckDB: no package -- see README.md, Build.
# Ninja is used when installed and the build dir is fresh; ccache / mold are
# picked up by CMake if present.
set -e
cd "$(dirname "${BASH_SOURCE[0]}")"

# ── Dependencies ──────────────────────────────────────────────────────────────
# If something the build needs is missing, say what it is and print the line
# that installs it. This never installs anything itself.
#   ./build.sh --deps        only check; lists the optional extras too
#   SKIP_DEPS=1 ./build.sh   build without checking
# req/opt | test (any one passing will do) | what it is | Fedora | Debian/Ubuntu | Arch
DEPS=(
    "req|cmd:cmake|cmake (runs the build)|cmake|cmake|cmake"
    "req|cmd:c++|a C++ compiler|gcc-c++|g++|gcc"
    "req|cmd:make,cmd:ninja|make|make|make|make"
    "req|cmd:pkg-config|pkg-config (finds libraries)|pkgconf-pkg-config|pkg-config|pkgconf"
    "req|cmd:glib-compile-resources|GLib tools (pack the icons)|glib2-devel|libglib2.0-dev-bin|glib2-devel"
    "req|pc:gtkmm-4.0|gtkmm 4 (the windows and buttons)|gtkmm4.0-devel|libgtkmm-4.0-dev|gtkmm-4.0"
    "req|pc:spdlog,hdr:spdlog/spdlog.h|spdlog (logging)|spdlog-devel|libspdlog-dev|spdlog"
    "req|pc:libsecret-1|libsecret (passwords in the keyring)|libsecret-devel|libsecret-1-dev|libsecret"
    "opt|pc:sqlite3|SQLite|sqlite-devel|libsqlite3-dev|sqlite"
    "opt|pc:libmariadb|MariaDB / MySQL databases|mariadb-connector-c-devel|libmariadb-dev|mariadb-libs"
    "opt|pc:libpq|PostgreSQL databases|libpq-devel|libpq-dev|postgresql-libs"
)

dep_found() {   # dep_found "kind:name,kind:name" -- true if any one is here
    local t m IFS=,
    for t in $1; do
        case $t in
            cmd:*)  if command -v "${t#cmd:}" >/dev/null 2>&1; then return 0; fi ;;
            pc:*)   if pkg-config --exists "${t#pc:}" >/dev/null 2>&1; then return 0; fi ;;
            hdr:*)  if echo "#include <${t#hdr:}>" | "${CXX:-c++}" -E -x c++ - >/dev/null 2>&1; then return 0; fi ;;
            perl:*) m="${t#perl:}"
                    if perl -e "use ${m// /; use };" >/dev/null 2>&1; then return 0; fi ;;
        esac
    done
    return 1
}

check_deps() {   # check_deps req|opt -- lists what's missing; true if nothing is
    local want=$1 col=0 tool="" ids="" row need test what fed deb arch pkg
    local lacking=() pkgs=()
    if [ -r /etc/os-release ]; then ids=" $(. /etc/os-release; echo "${ID:-} ${ID_LIKE:-}") "; fi
    case $ids in
        *" fedora "*|*" rhel "*)   tool="sudo dnf install"; col=1 ;;
        *" debian "*|*" ubuntu "*) tool="sudo apt install"; col=2 ;;
        *" arch "*)                tool="sudo pacman -S --needed"; col=3 ;;
    esac
    for row in "${DEPS[@]}"; do
        IFS='|' read -r need test what fed deb arch <<< "$row"
        if [ "$need" != "$want" ] || dep_found "$test"; then continue; fi
        case $col in 1) pkg=$fed ;; 2) pkg=$deb ;; 3) pkg=$arch ;; *) pkg="-" ;; esac
        if [ $col != 0 ] && [ "$pkg" = "-" ]; then what="$what -- not packaged for this system"; fi
        lacking+=("$what")
        if [ "$pkg" != "-" ] && [[ " ${pkgs[*]-} " != *" $pkg "* ]]; then pkgs+=("$pkg"); fi
    done
    if [ ${#lacking[@]} -eq 0 ]; then return 0; fi
    echo ""
    if [ "$want" = req ]; then echo "Acorn needs these before it can build:"
    else echo "Optional -- Acorn builds without these, but does more with them:"; fi
    echo ""
    printf '    %s\n' "${lacking[@]}"
    echo ""
    if [ ${#pkgs[@]} -gt 0 ]; then
        echo "To install:"
        echo ""
        echo "    $tool ${pkgs[*]}"
        echo ""
    elif [ $col = 0 ]; then
        echo "Install the development packages for these with your system's package manager."
        echo ""
    fi
    return 1
}

if [ "${1:-}" = "--deps" ]; then
    ok=0
    if check_deps req; then echo "Acorn: everything needed to build is installed."; else ok=1; fi
    check_deps opt || true
    exit $ok
elif [ "${SKIP_DEPS:-0}" != 1 ] && ! check_deps req; then
    echo "Then run this again. (Nothing was installed or built."
    echo "To build without this check: SKIP_DEPS=1 ./build.sh)"
    exit 1
fi
# ──────────────────────────────────────────────────────────────────────────────


gen=()
if [[ ! -f build/CMakeCache.txt ]] && command -v ninja >/dev/null 2>&1; then
    gen=(-G Ninja)
fi
launcher=()
if command -v ccache >/dev/null 2>&1; then
    launcher=(-DCMAKE_CXX_COMPILER_LAUNCHER=ccache -DCMAKE_C_COMPILER_LAUNCHER=ccache)
fi
linker=()
if command -v mold >/dev/null 2>&1; then
    linker=(-DCMAKE_LINKER_TYPE=MOLD)
fi

cmake -B build "${gen[@]}" "${launcher[@]}" "${linker[@]}"
cmake --build build --target acorn acorn_selftest -j"$(nproc)"
echo ""
echo "Built: ./build/acorn  and  ./build/acorn_selftest"
echo "Smoke: ./build/acorn_selftest"
