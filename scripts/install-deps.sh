#!/bin/sh
set -eu

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
DEPS_DIR="$ROOT_DIR/deps"
SCENEFX_SRC="$DEPS_DIR/scenefx"
SCENEFX_BUILD="$SCENEFX_SRC/build"
LOCAL_PREFIX="$DEPS_DIR/local"

export PKG_CONFIG_PATH="$LOCAL_PREFIX/lib/pkgconfig:$LOCAL_PREFIX/lib64/pkgconfig:/usr/local/lib/pkgconfig:/usr/local/lib64/pkgconfig:$HOME/.local/lib/pkgconfig:${PKG_CONFIG_PATH:-}"

echo "==> Checking build tools..."
missing_tools=""
for cmd in git pkg-config meson ninja gcc; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        missing_tools="$missing_tools $cmd"
    fi
done

if [ -n "$missing_tools" ]; then
    echo "Error: missing required build tools:$missing_tools"
    echo "Install them first, e.g.:"
    echo "  Ubuntu/Debian: sudo apt install git pkg-config meson ninja-build build-essential"
    echo "  Arch:          sudo pacman -S git pkgconf meson ninja gcc"
    echo "  Fedora:        sudo dnf install git pkgconf-pkg-config meson ninja-build gcc"
    echo "  openSUSE:      sudo zypper install git pkgconf-pkg-config meson ninja gcc"
    echo "  Void:          sudo xbps-install -S git pkg-config meson ninja gcc"
    echo "  Alpine:        sudo apk add git pkgconf meson ninja build-base"
    echo "  Gentoo:        emerge dev-vcs/git dev-util/pkgconf dev-build/meson dev-build/ninja sys-devel/gcc"
    exit 1
fi

echo "==> Checking wlroots-0.20..."
if ! pkg-config --exists wlroots-0.20; then
    echo "Error: wlroots-0.20 development files were not found by pkg-config."
    echo "Install wlroots 0.20+ development packages first:"
    echo "  Ubuntu/Debian: sudo apt install libwlroots-0.20-dev (or build wlroots 0.20 from source)"
    echo "  Arch:          sudo pacman -S wlroots0.20"
    echo "  Fedora:        sudo dnf install wlroots-devel"
    echo "  openSUSE:      sudo zypper install wlroots-devel"
    echo "  Void:          sudo xbps-install -S wlroots0.20-devel"
    echo "  Alpine:        sudo apk add wlroots-dev"
    echo "  Gentoo:        emerge gui-libs/wlroots"
    exit 1
fi

if pkg-config --exists scenefx-0.5; then
    SFX_INC="$(pkg-config --variable=includedir scenefx-0.5 2>/dev/null || true)"
    if [ -f "$SFX_INC/scenefx-0.5/scenefx/types/wlr_scene.h" ] && \
       grep -q 'wlr_scene_buffer_set_gl_texture' "$SFX_INC/scenefx-0.5/scenefx/types/wlr_scene.h"; then
        echo "==> scenefx-0.5 (with AuraDE patches) is already available ($(pkg-config --modversion scenefx-0.5))."
        exit 0
    fi
fi

echo "==> Building scenefx-0.5 into $LOCAL_PREFIX ..."
mkdir -p "$DEPS_DIR"

if [ ! -f "$SCENEFX_SRC/meson.build" ]; then
    rm -rf "$SCENEFX_SRC"
    if ! git clone --branch 0.5.0 --depth 1 https://github.com/wlrfx/scenefx.git "$SCENEFX_SRC" 2>/dev/null; then
        git clone --depth 1 https://github.com/wlrfx/scenefx.git "$SCENEFX_SRC"
    fi
fi

PATCH_FILE="$ROOT_DIR/patches/scenefx-aurade.patch"
if [ -f "$PATCH_FILE" ] && ! grep -q 'wlr_scene_buffer_set_gl_texture' "$SCENEFX_SRC/include/scenefx/types/wlr_scene.h"; then
    echo "==> Applying AuraDE scenefx patch (Liquid Glass + NanoVG zero-copy GL texture)..."
    git -C "$SCENEFX_SRC" apply "$PATCH_FILE"
fi

rm -rf "$SCENEFX_BUILD"
meson setup "$SCENEFX_BUILD" "$SCENEFX_SRC" \
    --prefix="$LOCAL_PREFIX" \
    --libdir=lib \
    --buildtype=release \
    -Dexamples=false

ninja -C "$SCENEFX_BUILD"
ninja -C "$SCENEFX_BUILD" install

if [ -f "$LOCAL_PREFIX/lib/pkgconfig/scenefx-0.5.pc" ]; then
    sed -i 's|^prefix=.*|prefix=${pcfiledir}/../..|' "$LOCAL_PREFIX/lib/pkgconfig/scenefx-0.5.pc"
fi

if pkg-config --exists scenefx-0.5; then
    echo "==> scenefx-0.5 installed successfully to $LOCAL_PREFIX!"
    echo "You can now run: make -j\$(nproc)"
else
    echo "Error: scenefx-0.5 installation succeeded but pkg-config still cannot find it."
    exit 1
fi
