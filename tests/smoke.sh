#!/usr/bin/env bash
set -euo pipefail

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

mkdir -p "$tmp/tree/sub"
dd if=/dev/zero of="$tmp/tree/sub/large.bin" bs=1048576 count=1 status=none
printf 'small' > "$tmp/tree/small.txt"

./cscan --quiet --all --threshold 512KB --output "$tmp/scan.txt" "$tmp/tree" >/dev/null

grep -F "[FILE]:$tmp/tree/sub/large.bin,1MB" "$tmp/scan.txt"
grep -F "[FILE_DIR]:$tmp/tree/sub,1MB" "$tmp/scan.txt"
grep -F "[FILE_DIR]:$tmp/tree,1MB" "$tmp/scan.txt"

if grep -F "$tmp/tree/small.txt" "$tmp/scan.txt" >/dev/null; then
  echo "small file was not expected" >&2
  exit 1
fi
