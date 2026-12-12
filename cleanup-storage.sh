#!/usr/bin/env bash
# Removes old compile requests (keeps the newest KEEP_REQUESTS) and duplicate libraries.
set -u
ROOT="$(cd "$(dirname "$0")" && pwd)"
KEEP_REQUESTS="${KEEP_REQUESTS:-50}"
REQ_DIR="$ROOT/.compile-requests"
LIB_DIR="$ROOT/libraries"

echo "Before:"
du -sh "$REQ_DIR" "$LIB_DIR" 2>/dev/null
echo "requests: $(ls "$REQ_DIR" 2>/dev/null | wc -l)  libraries: $(ls "$LIB_DIR" 2>/dev/null | wc -l)"

# 1. Keep only the newest requests (timestamp is part of the file name).
if [ -d "$REQ_DIR" ]; then
  find "$REQ_DIR" -maxdepth 1 -type f -name 'build-*.json' -printf '%f\n' \
    | sed -E 's/^build-([0-9]+)-.*/\1 &/' \
    | sort -n \
    | head -n "-$KEEP_REQUESTS" \
    | cut -d' ' -f2- \
    | while IFS= read -r f; do rm -f "$REQ_DIR/$f"; done
fi

# 2. Remove libraries whose content is identical to a file already kept.
if [ -d "$LIB_DIR" ]; then
  find "$LIB_DIR" -maxdepth 1 -type f -name '*.zip' -printf '%f\n' | sort \
    | while IFS= read -r f; do
        printf '%s  %s\n' "$(md5sum "$LIB_DIR/$f" | cut -d' ' -f1)" "$f"
      done \
    | sort -k1,1 -k2,2 \
    | awk 'seen[$1]++ { print $2 }' \
    | while IFS= read -r dup; do rm -f "$LIB_DIR/$dup"; echo "removed duplicate: $dup"; done
fi

echo "After:"
du -sh "$REQ_DIR" "$LIB_DIR" 2>/dev/null
echo "requests: $(ls "$REQ_DIR" 2>/dev/null | wc -l)  libraries: $(ls "$LIB_DIR" 2>/dev/null | wc -l)"
