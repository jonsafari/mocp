#!/usr/bin/env bash
# Build MOC on macOS (tested on Apple Silicon, macOS 26, Homebrew prefix /opt/homebrew).
#
# What this does:
#   1. Installs Homebrew packages MOC needs that don't ship with macOS.
#   2. Runs autoreconf to regenerate ./configure.
#   3. Configures with the right include/lib paths and a CFLAGS workaround for
#      the AX_PTHREAD probe (which fails under -Wextra -Werror on clang).
#   4. Builds.
#
# The ffmpeg decoder plugin is disabled: its source targets the FFmpeg 3.x API,
# which is incompatible with the FFmpeg 8.x Homebrew ships. The remaining
# decoders (flac, vorbis, sndfile, speex) cover ogg/flac/wav/speex playback.
#
# The only audio backend that builds on macOS is JACK. To actually hear audio,
# run a JACK daemon bridged to CoreAudio (see README-MACOS.md).

set -euo pipefail

BREW_PREFIX="${BREW_PREFIX:-$(brew --prefix)}"

REQUIRED_FORMULAE=(
  autoconf automake libtool pkg-config gettext
  berkeley-db popt libid3tag libiconv ncurses
  flac libvorbis libsndfile speex libsamplerate
  jack
)

echo "==> Installing Homebrew dependencies (existing ones are skipped)"
brew install "${REQUIRED_FORMULAE[@]}"

echo "==> Regenerating configure script"
autoreconf -if

BDB="$BREW_PREFIX/opt/berkeley-db"
NCURSES="$BREW_PREFIX/opt/ncurses"
POPT="$BREW_PREFIX/opt/popt"
ID3="$BREW_PREFIX/opt/libid3tag"
ICONV="$BREW_PREFIX/opt/libiconv"
LTDL="$BREW_PREFIX/opt/libtool"

export PKG_CONFIG_PATH="$NCURSES/lib/pkgconfig:$POPT/lib/pkgconfig:$ID3/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
export CPPFLAGS="-I$BDB/include -I$NCURSES/include -I$POPT/include -I$ID3/include -I$ICONV/include -I$LTDL/include"
export LDFLAGS="-L$BDB/lib -L$NCURSES/lib -L$POPT/lib -L$ID3/lib -L$ICONV/lib -L$LTDL/lib"
# AX_PTHREAD's probe sets a parameter it doesn't use, which fails under -Werror.
export CFLAGS="${CFLAGS:--g -O2} -Wno-error=unused-but-set-parameter"

PREFIX="${PREFIX:-$HOME/.local}"

echo "==> Configuring (prefix=$PREFIX, ffmpeg disabled)"
./configure \
  --prefix="$PREFIX" \
  --without-ffmpeg \
  --with-libiconv-prefix="$ICONV"

JOBS="${JOBS:-$(sysctl -n hw.ncpu)}"
echo "==> Building with -j$JOBS"
make -j"$JOBS"

cat <<EOF

Build complete. Binary is at: $(pwd)/mocp

To install into $PREFIX (no sudo needed):
  make install

To play audio you also need a JACK server running. See README-MACOS.md.
EOF
