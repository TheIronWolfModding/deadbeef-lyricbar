#!/usr/bin/env bash
set -euo pipefail

root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
bin="$(mktemp "${TMPDIR:-/tmp}/lyricbar-unescape-test.XXXXXX")"
trap 'rm -f "$bin"' EXIT

"${CXX:-g++}" -std=c++23 -Wall -Wextra -pedantic \
	"$root/tests/test_lyrics_unescape.cpp" -o "$bin"
"$bin"
