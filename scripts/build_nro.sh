#!/usr/bin/env bash
# Builds rekanged.nro, the Nintendo Switch port, from your own default.xbe. On Windows start build_nro.bat, which runs
# this in devkitPro's shell; on Linux and macOS run it directly.
#
#   1. checks the tools and the prebuilt Switch libraries
#   2. checks default.xbe and picks the config of its disc
#   3. builds the recompiler (build/host) and makes the game's code (generated/game), only when something changed
#   4. builds the NRO (build/switch), checks it and lays it out for the SD card (release/nro)
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: build_nro [options]

  --xbe FILE       your default.xbe (default: assets/default.xbe)
  --iso FILE       take default.xbe out of your disc image (Windows only)
  --nvk DIR        folder with lib/libvulkan.a and include/  (default: third_party/nvk)
  --glslang DIR    folder with lib/libglslang.a and include/ (default: third_party/glslang)
  --out DIR        where the SD card layout goes (default: release/nro)
  --jobs N         parallel compile jobs (default: all cores)
  --clean          build the NRO from scratch
  --regenerate     make the game's code again even if it is up to date
  --check          only check the tools, the libraries and default.xbe
  --install-deps   install the missing devkitPro packages with pacman first
  --help           this text
EOF
}

say()  { printf '      %s\n' "$*"; }
step() { printf '\n[%s/4] %s\n' "$1" "$2"; }
die()  { printf '\n  NRO BUILD FAILED: %s\n' "$1" >&2; shift; for l in "$@"; do printf '    %s\n' "$l" >&2; done; exit 1; }

IS_MSYS=0
case "$(uname -s)" in MSYS*|MINGW*|CYGWIN*) IS_MSYS=1 ;; esac

# a path as the user knows it, for messages
show() { if [ "$IS_MSYS" = 1 ]; then cygpath -m -- "$1"; else printf '%s' "$1"; fi; }

# a path as the user typed it (C:\... on Windows), made absolute before the script changes folder
abspath() {
    local p=$1
    if [ "$IS_MSYS" = 1 ]; then p=$(cygpath -u -- "$p"); fi
    case "$p" in /*) ;; *) p="$PWD/$p" ;; esac
    printf '%s' "$p"
}

XBE= ISO= NVK= GLSLANG= OUT= JOBS= CLEAN=0 REGENERATE=0 CHECK=0 INSTALL=0
while [ $# -gt 0 ]; do
    case "$1" in
        --xbe|--iso|--nvk|--glslang|--out|--jobs)
            [ $# -ge 2 ] && [ -n "$2" ] || die "$1 needs a value"
            case "$1" in
                --xbe) XBE=$(abspath "$2") ;;
                --iso) ISO=$(abspath "$2") ;;
                --nvk) NVK=$(abspath "$2") ;;
                --glslang) GLSLANG=$(abspath "$2") ;;
                --out) OUT=$(abspath "$2") ;;
                --jobs) JOBS=$2 ;;
            esac
            shift 2 ;;
        --clean) CLEAN=1; shift ;;
        --regenerate) REGENERATE=1; shift ;;
        --check) CHECK=1; shift ;;
        --install-deps) INSTALL=1; shift ;;
        --help|-h) usage; exit 0 ;;
        *) usage >&2; die "unknown option $1" ;;
    esac
done
case "$JOBS" in *[!0-9]*|0) die "--jobs needs a number above 0" ;; esac
if [ -n "$XBE" ] && [ -n "$ISO" ]; then die "give either --xbe or --iso, not both"; fi

if [ "$IS_MSYS" = 1 ]; then
    # devkitPro's shell always has it mounted here, whatever the Windows variable says
    DEVKITPRO=/opt/devkitpro
    export PATH="/usr/bin:$PATH"
fi
export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
export PATH="$PATH:$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin"

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$ROOT"
NVK=${NVK:-$ROOT/third_party/nvk}
GLSLANG=${GLSLANG:-$ROOT/third_party/glslang}
OUT=${OUT:-$ROOT/release/nro}

sha1_of() { if command -v sha1sum >/dev/null; then sha1sum; else shasum; fi | cut -d' ' -f1; }

# ---------------------------------------------------------------------------------------------------------------------
step 1 "Tools and libraries"

DKP_PACKAGES="switch-dev switch-pkg-config switch-zlib switch-libzstd switch-libexpat"
if [ "$IS_MSYS" = 1 ]; then
    INSTALL_CMD="pacman -Sy --needed $DKP_PACKAGES cmake ninja gcc git"
elif command -v dkp-pacman >/dev/null; then
    INSTALL_CMD="sudo dkp-pacman -Sy --needed $DKP_PACKAGES"
else
    INSTALL_CMD="sudo pacman -Sy --needed $DKP_PACKAGES"
fi
if [ "$INSTALL" = 1 ]; then
    say "$INSTALL_CMD"
    $INSTALL_CMD || die "the packages could not be installed"
fi

missing=()
for t in cmake ninja git; do
    command -v "$t" >/dev/null || missing+=("$t")
done
if ! command -v c++ >/dev/null && ! command -v g++ >/dev/null && ! command -v clang++ >/dev/null; then
    missing+=("a C++ compiler for this computer (gcc or clang)")
fi
P=$DEVKITPRO/portlibs/switch
need() { [ -e "$1" ] || [ -e "$1.exe" ] || missing+=("$2"); }
need "$DEVKITPRO/devkitA64/bin/aarch64-none-elf-g++" "devkitA64"
need "$DEVKITPRO/libnx/lib/libnx.a" "libnx"
need "$DEVKITPRO/cmake/Switch.cmake" "switch-cmake"
need "$DEVKITPRO/tools/bin/elf2nro" "switch-tools"
need "$P/bin/aarch64-none-elf-pkg-config" "switch-pkg-config"
need "$P/lib/libz.a" "switch-zlib"
need "$P/lib/libzstd.a" "switch-libzstd"
need "$P/lib/libexpat.a" "switch-libexpat"
if [ ${#missing[@]} -gt 0 ]; then
    hint="or run this again with --install-deps"
    [ "$IS_MSYS" = 1 ] || hint="cmake, ninja, git and the C++ compiler come from your system's own packages"
    die "missing tools" "${missing[@]}" "" "Install them with:" "  $INSTALL_CMD" "$hint"
fi
say "devkitA64 $("$DEVKITPRO/devkitA64/bin/aarch64-none-elf-g++" -dumpversion), $(cmake --version | head -n 1)"

missing=()
for f in "$NVK/lib/libvulkan.a" "$NVK/include/vulkan/vulkan.h" \
         "$GLSLANG/lib/libglslang.a" "$GLSLANG/lib/libglslang-default-resource-limits.a" \
         "$GLSLANG/include/glslang/Public/ShaderLang.h"; do
    [ -f "$f" ] || missing+=("$(show "$f")")
done
if [ ${#missing[@]} -gt 0 ]; then
    die "prebuilt Switch libraries are missing (they are not in this repository)" "${missing[@]}" "" \
        "NVK is Mesa's Vulkan driver built for the Switch (mesa-switch), glslang is version 15.4 built with devkitA64." \
        "Download them from the NRO build tool release and copy its files into the repository root:" \
        "  https://github.com/VadimVF2312/ReKANGED/releases/tag/switch-port-v0.2" \
        "Or put them there yourself, or point to them with --nvk and --glslang (port/switch/README.md)."
fi
say "NVK      $(show "$NVK")"
say "glslang  $(show "$GLSLANG")"

# ---------------------------------------------------------------------------------------------------------------------
step 2 "default.xbe"

GAME_XBE=$ROOT/assets/default.xbe
if [ -n "$ISO" ]; then
    [ -f "$ISO" ] || die "$(show "$ISO") does not exist"
    [ "$IS_MSYS" = 1 ] || die "--iso works on Windows only" "Extract default.xbe with extract-xiso and give it with --xbe."
    XBE=$ROOT/build/from_iso/default.xbe
    powershell.exe -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "$ROOT/scripts/get_xbe.ps1")" \
        -Iso "$(cygpath -w "$ISO")" -Out "$(cygpath -w "$ROOT/build/from_iso")" </dev/null ||
        die "default.xbe could not be taken out of $(show "$ISO")"
fi
XBE=${XBE:-$GAME_XBE}
[ -f "$XBE" ] || die "$(show "$XBE") does not exist" \
    "Put default.xbe of your own European (PAL) disc in assets, or use --xbe FILE or --iso FILE."

XBE_SHA1=$(sha1_of <"$XBE")
case "$XBE_SHA1" in
    7c665c36d4883e087d949d0b6961dd6465484456|5e0aeb15d63d2322209013df3b13b14545ac2d7b)
        CONFIG=config/game.toml EN=OFF
        say "European disc, five languages" ;;
    ca906ba5a9459da4309df1d185683f4293c9d2ed|19aa3175ed8b31454a1d40e3cae34f5fd92b5505)
        CONFIG=config/game_en.toml EN=ON
        say "European disc, English only (the Switch port was never tested with it)" ;;
    *)
        die "$(show "$XBE") is not from a supported disc" "sha1 $XBE_SHA1" \
            "Supported: True Crime: Streets of LA, Xbox, European (PAL), five languages or English only." ;;
esac
say "sha1 $XBE_SHA1"

if [ "$CHECK" = 1 ]; then
    printf '\n  Everything needed for the build is there.\n'
    exit 0
fi

# the configs and the build read assets/default.xbe
if [ ! -f "$GAME_XBE" ]; then
    mkdir -p "$ROOT/assets"
    cp "$XBE" "$GAME_XBE"
elif [ "$(sha1_of <"$GAME_XBE")" != "$XBE_SHA1" ]; then
    die "assets/default.xbe is already there and is a different file" "Move it away, then run this again."
fi

# ---------------------------------------------------------------------------------------------------------------------
step 3 "Game code"

mkdir -p build
BUILD_ARGS=()
[ -z "$JOBS" ] || BUILD_ARGS=(--parallel "$JOBS")

# a second try without the old cache: it may point to folders that are gone
cmake -S port/host-tools -B build/host -G Ninja -DCMAKE_BUILD_TYPE=Release >build/host.log 2>&1 ||
    cmake --fresh -S port/host-tools -B build/host -G Ninja -DCMAKE_BUILD_TYPE=Release >build/host.log 2>&1 ||
    { tail -n 30 build/host.log >&2; die "the recompiler could not be configured" "Full log: build/host.log"; }
cmake --build build/host --target xbe_recomp ${BUILD_ARGS[@]+"${BUILD_ARGS[@]}"} || die "the recompiler did not build"

# What the generated code depends on, and the code itself: the PC build writes the same folder.
GEN=generated/game
STAMP=$GEN/.nro_stamp
inputs_id() {
    {
        echo "$XBE_SHA1"
        find "$CONFIG" sdk/tools/recomp sdk/xdk -type f | LC_ALL=C sort | while IFS= read -r f; do
            echo "$f"; cat "$f"
        done
    } | sha1_of
}
output_id() { find "$GEN" -type f ! -name .nro_stamp | LC_ALL=C sort | while IFS= read -r f; do echo "$f"; cat "$f"; done | sha1_of; }

INPUTS=$(inputs_id)
if [ "$REGENERATE" = 0 ] && [ -f "$STAMP" ] && [ -f "$GEN/x86_func_mapping.cpp" ] &&
   [ "$(cat "$STAMP")" = "$INPUTS $(output_id)" ]; then
    say "up to date"
else
    say "recompiling default.xbe with $CONFIG ..."
    mkdir -p "$GEN"
    rm -f "$STAMP"
    ./build/host/xbe_recomp "$CONFIG" --xdk sdk/xdk || die "default.xbe could not be recompiled"
    [ -f "$GEN/x86_func_mapping.cpp" ] || die "the recompiler made no code in $GEN"
    echo "$INPUTS $(output_id)" >"$STAMP"
fi

# ---------------------------------------------------------------------------------------------------------------------
step 4 "rekanged.nro"

FRESH=()
if [ "$CLEAN" = 1 ]; then
    FRESH=(--fresh)
    BUILD_ARGS+=(--clean-first)
fi
cmake ${FRESH[@]+"${FRESH[@]}"} -S port/switch -B build/switch -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/Switch.cmake" -DCMAKE_BUILD_TYPE=Release \
    -DREKANGED_EN_DISC=$EN -DREKANGED_NVK_SDK="$NVK" -DREKANGED_GLSLANG="$GLSLANG" >build/switch.log 2>&1 ||
    { tail -n 30 build/switch.log >&2; die "the Switch build could not be configured" "Full log: build/switch.log"; }
say "the first build takes a while ..."
cmake --build build/switch ${BUILD_ARGS[@]+"${BUILD_ARGS[@]}"} || die "the NRO did not build, see the first error above"

NRO=build/switch/rekanged.nro
[ -f "$NRO" ] || die "$NRO was not made"
# the header: "NRO0" at 0x10, the size of the code at 0x18, then the icon and title ("ASET") right behind the code
SIZE=$(($(wc -c <"$NRO")))
CODE=$(($(od -An -tu4 -j24 -N4 "$NRO")))
[ "$(dd if="$NRO" bs=1 skip=16 count=4 2>/dev/null)" = NRO0 ] && [ "$CODE" -gt 0 ] && [ "$CODE" -lt "$SIZE" ] &&
    [ "$(tail -c +$((CODE + 1)) "$NRO" | dd bs=1 count=4 2>/dev/null)" = ASET ] || die "$NRO is damaged, try --clean"

SD=$OUT/switch/rekanged
mkdir -p "$SD/game"
cp "$NRO" "$SD/rekanged.nro"
cat >"$SD/game/PUT YOUR GAME HERE.txt" <<EOF
Copy here from your own disc:
  default.xbe   (sha1 $XBE_SHA1)
  Data          (the whole folder)
EOF

printf '\n  rekanged.nro built (%s MB).\n' "$((SIZE / 1048576))"
say "$(show "$SD/rekanged.nro")"
say "Copy the switch folder from $(show "$OUT") to the SD card,"
say "then default.xbe and Data into /switch/rekanged/game."
say "The NRO contains code made from your default.xbe: keep it to yourself, do not share it."
