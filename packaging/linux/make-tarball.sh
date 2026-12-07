#!/bin/sh
# Makes the Linux package (D36.13): FloServer-<version>-linux-x64.tar.gz and
# its .sha256, from a release build's bin folder.
#
#   packaging/linux/make-tarball.sh <build>/bin <output folder>
#
# Inside, one top folder (floserver-<version>/) with bin/flo, bin/floserverd,
# bin/floserver-shim, install.sh, VERSION, LICENSE.txt and README.md: plain
# files and folders only, since the app's unpacker (core/tar_extract.h)
# refuses links. Files are sorted and owned by 0:0 with one fixed time, so
# the same build gives the same bytes.

set -eu
[ $# -eq 2 ] || { echo "Usage: $0 <build>/bin <output folder>" >&2; exit 2; }
bin=$1
out=$2
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd -P)
repo=$(CDPATH='' cd -- "$here/../.." && pwd -P)

for program in flo floserverd floserver-shim; do
    [ -x "$bin/$program" ] || { echo "$bin/$program is missing" >&2; exit 1; }
done
version=$("$bin/flo" version | sed -n 's/^FloServer \([0-9][0-9]*\.[0-9][0-9]*\.[0-9][0-9]*\)$/\1/p')
[ -n "$version" ] || { echo "$bin/flo doesn't say its version" >&2; exit 1; }

work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
top=$work/floserver-$version
mkdir -p -- "$top/bin"
for program in flo floserverd floserver-shim; do
    cp -- "$bin/$program" "$top/bin/$program"
    strip --strip-unneeded "$top/bin/$program"
    chmod 755 "$top/bin/$program"
done
cp -- "$here/install.sh" "$top/install.sh"
chmod 755 "$top/install.sh"
cp -- "$here/README.md" "$top/README.md"
cp -- "$repo/LICENSE.txt" "$top/LICENSE.txt"
printf '%s\n' "$version" > "$top/VERSION"
chmod 644 "$top/README.md" "$top/LICENSE.txt" "$top/VERSION"
chmod 755 "$top" "$top/bin"  # whatever the umask: the same bytes

mkdir -p -- "$out"
name=FloServer-$version-linux-x64.tar.gz
# The commit's time, so a rebuild of the same commit gives the same file.
stamp=${SOURCE_DATE_EPOCH:-$(git -C "$repo" log -1 --format=%ct 2>/dev/null || echo 0)}
(cd -- "$work" && tar --format=ustar --sort=name --owner=0 --group=0 --numeric-owner \
    --mtime="@$stamp" -cf - "floserver-$version") | gzip -9n > "$out/$name"
(cd -- "$out" && sha256sum -- "$name" > "$name.sha256")
echo "$out/$name"
