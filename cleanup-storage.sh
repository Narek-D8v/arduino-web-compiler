#!/usr/bin/env bash
# Removes old compile requests (keeps the newest KEEP_REQUESTS) and duplicate libraries.
# Works in Git Bash (Windows), Linux and macOS.
set -u
ROOT="$(cd "$(dirname "$0")" && pwd)"
KEEP_REQUESTS="${KEEP_REQUESTS:-50}"
REQ_DIR="$ROOT/.compile-requests"
LIB_DIR="$ROOT/libraries"

hash_file() {
  if command -v md5sum >/dev/null 2>&1; then
    md5sum "$1" | cut -d' ' -f1
  elif command -v md5 >/dev/null 2>&1; then
    md5 -q "$1"
  else
    cksum "$1" | cut -d' ' -f1-2
  fi
}

echo "Before:"
du -sh "$REQ_DIR" "$LIB_DIR" 2>/dev/null
echo "requests: $(ls -1 "$REQ_DIR" 2>/dev/null | wc -l)  libraries: $(ls -1 "$LIB_DIR" 2>/dev/null | wc -l)"

# 1. Keep only the newest requests (timestamp is part of the file name).
if [ -d "$REQ_DIR" ]; then
  ls -1 "$REQ_DIR" 2>/dev/null \
    | grep -E '^build-[0-9]+-.*\.json$' \
    | sed -E 's/^build-([0-9]+)-.*/\1 &/' \
    | sort -n \
    | head -n "-$KEEP_REQUESTS" \
    | cut -d' ' -f2- \
    | while IFS= read -r f; do [ -n "$f" ] && rm -f "$REQ_DIR/$f"; done
fi

# 2. Remove libraries whose content is identical to a file already kept.
if [ -d "$LIB_DIR" ]; then
  ls -1 "$LIB_DIR" 2>/dev/null \
    | grep -iE '\.zip$' \
    | sort \
    | while IFS= read -r f; do
        printf '%s  %s\n' "$(hash_file "$LIB_DIR/$f")" "$f"
      done \
    | sort -k1,1 -k2,2 \
    | awk 'seen[$1]++ { print $2 }' \
    | while IFS= read -r dup; do [ -n "$dup" ] && rm -f "$LIB_DIR/$dup" && echo "removed duplicate: $dup"; done
fi

echo "After:"
du -sh "$REQ_DIR" "$LIB_DIR" 2>/dev/null
echo "requests: $(ls -1 "$REQ_DIR" 2>/dev/null | wc -l)  libraries: $(ls -1 "$LIB_DIR" 2>/dev/null | wc -l)"
