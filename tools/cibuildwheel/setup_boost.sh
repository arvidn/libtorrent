#!/bin/bash

# This script is meant to be called by cibuildwheel. It should run on github
# actions Linux, Mac and Windows.

set -ex

VERSION="$1"
BOOST_ROOT="$2"

case "$VERSION" in
	1.83.0) BOOST_HASH=c0685b68dd44cc46574cce86c4e17c0f611b15e195be9848dfd0769a0a207628;;
	*)
		echo "Add a SHA-256 hash for Boost ${VERSION} to $0" >&2
		exit 1
		;;
esac

VUNDER="${VERSION//./_}"

TEMP_ARCHIVE="$(mktemp)"
trap 'rm -f "$TEMP_ARCHIVE"' EXIT

mkdir -p "$BOOST_ROOT"

curl -fL -o "$TEMP_ARCHIVE" "https://archives.boost.io/release/${VERSION}/source/boost_${VUNDER}.tar.gz"

if command -v sha256sum >/dev/null 2>&1; then
	sha256sum -c - <<< "${BOOST_HASH} *${TEMP_ARCHIVE}"
else
	shasum -a 256 -c - <<< "${BOOST_HASH} *${TEMP_ARCHIVE}"
fi

tar -z -x -C "$BOOST_ROOT" -f "$TEMP_ARCHIVE" --strip-components 1
rm "$TEMP_ARCHIVE"
trap - EXIT

cd "$BOOST_ROOT"

./bootstrap.sh

cat ./project-config.jam

./b2 headers
