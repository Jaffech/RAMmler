#!/bin/bash
# Fetches the static C library and libgcc for "make static" in a build
# for x86-64-v3 and unpacks them into toolchain/x86-64-v3/.
#
# Only needed on a system whose own static libraries are built for a
# higher ISA level than RAMmler targets - CachyOS with the v4/znver4
# repositories: its libc.a and libgcc.a contain AVX-512 in code that
# runs at every program start, so a static binary linked against them
# dies with an illegal instruction on any CPU without AVX-512, before
# it prints a single line. On a distribution with generic packages
# "make static" works without this script.
#
# The packages come from the CachyOS x86-64-v3 repository, in the same
# upstream version as the installed glibc and gcc (the headers the
# build uses belong to those). Nothing is installed or replaced on the
# system - the files are only unpacked into the project directory.
#
#   bash misc/static_libs.sh
#
# Run it again after a glibc or gcc update; "make static" compares the
# versions recorded here against the installed ones and says so.
set -euo pipefail
cd "$(dirname "$0")/.."

DEST=toolchain/x86-64-v3
REPO=cachyos-v3
MIRRORLIST=/etc/pacman.d/cachyos-v3-mirrorlist

die() { echo "ERROR: $*" >&2; exit 1; }
for tool in pacman pacman-key curl bsdtar sha256sum gcc getconf; do
  command -v "$tool" >/dev/null || die "$tool not found"
done
[ -r "$MIRRORLIST" ] || die "$MIRRORLIST not found (not a CachyOS system?)"

server=$(grep -m1 -E '^Server' "$MIRRORLIST" \
         | sed -E 's/^Server *= *//; s/\$arch_v3/x86_64_v3/; s/\$arch/x86_64/; s/\$repo/'"$REPO"'/')
[ -n "$server" ] || die "no server in $MIRRORLIST"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/db" "$tmp/root"

echo "Repository: $server"
curl -fsSL -o "$tmp/$REPO.db" "$server/$REPO.db"
bsdtar -xf "$tmp/$REPO.db" -C "$tmp/db"

files=()
for pkg in glibc gcc; do
  installed=$(pacman -Q "$pkg" | awk '{print $2}')
  upstream=${installed%-*}
  desc=$(ls -d "$tmp/db/$pkg-$upstream-"*/ 2>/dev/null | head -1)
  [ -n "$desc" ] || die "$REPO has no $pkg $upstream (installed: $installed) - update the system first"
  file=$(awk '/^%FILENAME%/ { getline; print }' "$desc/desc")
  sha=$(awk '/^%SHA256SUM%/ { getline; print }' "$desc/desc")
  echo "Fetching $file ..."
  curl -fSL --progress-bar -o "$tmp/$file" "$server/$file"
  curl -fsSL -o "$tmp/$file.sig" "$server/$file.sig"
  echo "$sha  $tmp/$file" | sha256sum -c --quiet - || die "checksum mismatch: $file"
  pacman-key --verify "$tmp/$file.sig" "$tmp/$file" >/dev/null 2>&1 \
    || die "signature check failed: $file"
  files+=("$file")
  # Static archives and startup objects only - no shared objects, no
  # binaries, no headers. One pattern set per package: bsdtar treats a
  # pattern without a match as an error.
  case $pkg in
    glibc) bsdtar -xf "$tmp/$file" -C "$tmp/root" \
             --include='usr/lib/lib*.a' --include='usr/lib/*crt*.o' ;;
    # The 32/ subdirectory holds the multilib (i386) variants under the
    # same file names - they must not end up in the flat target folder.
    gcc)   bsdtar -xf "$tmp/$file" -C "$tmp/root" --exclude='usr/lib/gcc/*/*/32/*' \
             --include='usr/lib/gcc/*/*/libgcc*.a' \
             --include='usr/lib/gcc/*/*/libatomic*.a' \
             --include='usr/lib/gcc/*/*/crt*.o' ;;
  esac
done

rm -rf "$DEST"
mkdir -p "$DEST"
# -L: libatomic_asneeded.a is a symlink to libatomic.a.
find "$tmp/root" \( -type f -o -type l \) \( -name '*.a' -o -name '*.o' \) \
     -exec cp -L {} "$DEST/" \;
for need in libc.a libm.a libgcc.a libgcc_eh.a crt1.o crti.o crtn.o crtbeginT.o crtend.o; do
  [ -f "$DEST/$need" ] || die "$need missing after unpacking"
done
# glibc ships some archives as linker scripts that name their parts by
# absolute path (libm.a: "GROUP ( /usr/lib/libm-2.44.a /usr/lib/libmvec.a )").
# Left as they are, the link would quietly take those parts from the
# system again - exactly what this folder exists to avoid.
for f in "$DEST"/*.a; do
  if head -c 64 "$f" | grep -q 'GNU ld script'; then
    sed -i -E 's#/usr/lib(64)?/##g' "$f"
  fi
done

# What "make static" compares against the system (see Makefile).
{
  getconf GNU_LIBC_VERSION
  echo "gcc $(gcc -dumpfullversion)"
} > "$DEST/VERSIONS"
printf '%s\n' "${files[@]}" > "$DEST/PACKAGES"

echo "Done: $(find "$DEST" -type f | wc -l) files in $DEST ($(du -sh "$DEST" | cut -f1))"
