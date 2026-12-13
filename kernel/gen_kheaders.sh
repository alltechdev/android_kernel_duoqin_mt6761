#!/bin/bash
# SPDX-License-Identifier: GPL-2.0

# Generate the IKHEADERS archive from source and generated headers.
set -eo pipefail
tarfile=$1
cache=kernel/kheaders.sha256
cpio_dir="$(pwd)/$tarfile.tmp"

headers()
{
	find include/ "arch/$SRCARCH/include/" -name '*.h' -print0
}

# File sizes and rounded mtimes can hide edits. Include generated config
# and compile.h, which carry the identity of the final linked kernel.
fingerprint()
{
	(cd "$1" && headers | LC_ALL=C sort -z | xargs -0 -r sha256sum) |
		sha256sum
}

inputs=$(fingerprint "$srctree"; fingerprint .; sha256sum "$0")
if [ -f "$tarfile" ] && [ -f "$cache" ] &&
	[ "$(cat "$cache")" = "$inputs
$(sha256sum "$tarfile")" ]; then
	exit 0
fi

if [ "${quiet}" != "silent_" ]; then
	echo "  GEN     $tarfile"
fi

rm -rf "$cpio_dir"
mkdir "$cpio_dir"
trap 'rm -rf "$cpio_dir"; rm -f "$tarfile.new" "$cache.new"' EXIT

# Use the host cpio. Generated headers take precedence in O= builds.
(cd "$srctree" && headers | cpio --quiet -0pdu "$cpio_dir")
if [ ! "$srctree" -ef . ]; then
	headers | cpio --quiet -0pdu "$cpio_dir"
fi

# Strip comments except SPDX notices. Batch files per Perl process.
find "$cpio_dir" -type f -print0 |
	xargs -0 -r -P8 -n64 perl -0777 -pi -e 's/\/\*((?!SPDX).)*?\*\///smg;'

tar --sort=name -Jcf "$tarfile.new" -C "$cpio_dir" .
mv "$tarfile.new" "$tarfile"
printf '%s\n' "$inputs" "$(sha256sum "$tarfile")" > "$cache.new"
mv "$cache.new" "$cache"
