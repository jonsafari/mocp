#!/bin/bash

#
# MOC - music on console
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; either version 2 of the License, or
# (at your option) any later version.
#

# Build MOC as an AppImage.
#
# Usage: tools/make-appimage.sh [OUTPUT-DIR [BUILD-DIR]]
#
# OUTPUT-DIR is the current directory by default.  BUILD-DIR must be empty or
# not exist; by default it's a temporary directory which is removed at the end.
# The source tree is not modified.
#
# Needed: the usual build tools, patchelf, and appimagetool, which is
# downloaded if it isn't installed.  CC, CFLAGS, CPPFLAGS, LDFLAGS,
# LD_LIBRARY_PATH and PKG_CONFIG_PATH are respected.
#
# What is in the AppImage and what comes from the host:
#
#  - glibc comes from the host, so the host's glibc can't be older than the one
#    used for the build.  Build on the oldest system you want to support.
#  - libpipewire and libasound come from the host, because they load their own
#    plugins and configuration from the host's directories and must match them.
#    Copies are included, but used only if the host has no such library, so
#    that MOC can start and use the other sound driver.
#  - JACK and SNDIO are disabled: their libraries must match the host's server,
#    and MOC couldn't start on hosts without them.
#  - Everything else is included.

set -euo pipefail

die () { echo "$(basename "$0"): $*" >&2; exit 1; }

SRC=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "${1:-.}"
OUT=$(cd "${1:-.}" && pwd)
ARCH=$(uname -m)

FROM_HOST='^lib(c|m|dl|rt|pthread|resolv|util|anl|mvec|nss_.*)\.so'
FALLBACK='^lib(asound|pipewire-0\.3)\.so'

command -v patchelf >/dev/null || die "patchelf is needed"

if [ $# -ge 2 ]
then
	mkdir -p "$2"
	BUILD=$(cd "$2" && pwd)
	[ -z "$(ls -A "$BUILD")" ] || die "$BUILD is not empty"
else
	BUILD=$(mktemp -d)
	trap 'rm -rf "$BUILD"' EXIT
fi

APPDIR=$BUILD/AppDir
LIB=$APPDIR/usr/lib
mkdir -p "$BUILD/src" "$LIB/fallback"

# Copy the sources without anything left by an earlier build.
tar -C "$SRC" -cf - --exclude=.git --exclude=autom4te.cache --exclude=.deps \
	--exclude=.libs --exclude='*.o' --exclude='*.lo' --exclude='*.la' \
	--exclude='config.status' --exclude='config.log' --exclude='config.h' \
	--exclude='stamp-h1' --exclude='Makefile' --exclude='*.AppImage' . |
	tar -C "$BUILD/src" -xf -

OPTIONS=(--prefix=/usr --without-jack --without-sndio)
if ! echo '#include <db.h>' | ${CC:-cc} ${CPPFLAGS:-} -E - >/dev/null 2>&1
then
	echo "NOTE: Berkeley DB (db.h) not found: building without the tags cache."
	OPTIONS+=(--disable-cache)
fi

cd "$BUILD/src"
echo "Building MOC..."
{
	autoreconf -fi
	./configure "${OPTIONS[@]}"
	make -j"$(nproc)"
	make install-strip DESTDIR="$APPDIR"
} >"$BUILD/build.log" 2>&1 || { tail -30 "$BUILD/build.log" >&2; die "build failed"; }
grep -A1 -E '^(Decoder plugins|Sound Drivers)' "$BUILD/build.log" | grep -v '^--'

# Without the .la files ltdl loads the .so files directly.
PLUGINS=$LIB/moc/decoder_plugins
rm -f "$PLUGINS"/*.la

echo "Adding libraries..."
LIBS=$(ldd "$APPDIR/usr/bin/mocp" "$PLUGINS"/*.so)
! grep 'not found' <<<"$LIBS" || die "missing libraries"
awk '$2 == "=>" && $1 !~ "/" { print $1, $3 }' <<<"$LIBS" | sort -u |
while read -r name path
do
	if [[ $name =~ $FROM_HOST ]]
	then
		continue
	elif [[ $name =~ $FALLBACK ]]
	then
		install -Dm755 "$path" "$LIB/fallback/$name/$name"
		patchelf --set-rpath '$ORIGIN/../..' "$LIB/fallback/$name/$name"
	else
		install -m755 "$path" "$LIB/$name"
		patchelf --set-rpath '$ORIGIN' "$LIB/$name"
	fi
done
patchelf --set-rpath '$ORIGIN/../lib' "$APPDIR/usr/bin/mocp"
patchelf --set-rpath '$ORIGIN/../..' "$PLUGINS"/*.so

# libmagic can read only a database of its own version.
MAGIC_DB=$(file --version 2>/dev/null | sed -n 's/^magic file from \([^:]*\).*/\1/p' || true)
if [ -n "$MAGIC_DB" ] && [ -f "$MAGIC_DB.mgc" ]
then
	install -Dm644 "$MAGIC_DB.mgc" "$APPDIR/usr/share/misc/magic.mgc"
fi

# The AppImage stays mounted as long as a process started from it runs, so it's
# there for the MOC server too.
cat >"$APPDIR/AppRun" <<'END'
#!/bin/sh
here=$(dirname "$(readlink -f "$0")")
export MOCP_PLUGIN_DIR="$here/usr/lib/moc/decoder_plugins"
export MOCP_THEMES_DIR="$here/usr/share/moc/themes"
export TERMINFO_DIRS="${TERMINFO_DIRS:+$TERMINFO_DIRS:}/etc/terminfo:/lib/terminfo:/usr/share/terminfo"
[ -f "$here/usr/share/misc/magic.mgc" ] && export MAGIC="$here/usr/share/misc/magic.mgc"
known=$(PATH="$PATH:/sbin:/usr/sbin" ldconfig -p 2>/dev/null)
for lib in "$here"/usr/lib/fallback/*
do
	case $known in
		*"$(basename "$lib")"*) ;;
		*) export LD_LIBRARY_PATH="${LD_LIBRARY_PATH:+$LD_LIBRARY_PATH:}$lib" ;;
	esac
done
exec "$here/usr/bin/mocp" "$@"
END
chmod 755 "$APPDIR/AppRun"

cat >"$APPDIR/mocp.desktop" <<'END'
[Desktop Entry]
Type=Application
Name=MOC
Comment=Music On Console
Exec=mocp
Icon=mocp
Terminal=true
Categories=AudioVideo;Audio;Player;ConsoleOnly;
END

cat >"$APPDIR/mocp.svg" <<'END'
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 64 64">
<rect width="64" height="64" rx="8" fill="#223"/>
<path d="M12 18l12 14-12 14" fill="none" stroke="#4cf" stroke-width="6"/>
<path d="M32 46h20" stroke="#4cf" stroke-width="6"/>
</svg>
END

TOOL=$(command -v appimagetool || true)
if [ -z "$TOOL" ]
then
	echo "Downloading appimagetool..."
	TOOL=$BUILD/appimagetool
	curl -fsSL --proto '=https' --proto-redir '=https' -o "$TOOL" \
		"https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-$ARCH.AppImage"
	chmod 755 "$TOOL"
fi

VERSION=$(sed -n 's/^AC_INIT(\[[^]]*\],\[\([^]]*\)\].*/\1/p' configure.in)
RESULT=$OUT/mocp-$VERSION-$ARCH.AppImage
ARCH=$ARCH APPIMAGE_EXTRACT_AND_RUN=1 "$TOOL" --no-appstream "$APPDIR" "$RESULT" \
	>"$BUILD/appimagetool.log" 2>&1 || { cat "$BUILD/appimagetool.log" >&2; die "appimagetool failed"; }

# The newest glibc symbol version that is used.
GLIBC=$(find "$APPDIR" -type f \( -name '*.so*' -o -name mocp \) -exec objdump -T {} + 2>/dev/null |
	grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1)
echo "Created $RESULT ($(du -h "$RESULT" | cut -f1), needs ${GLIBC/_/ } or later)"
