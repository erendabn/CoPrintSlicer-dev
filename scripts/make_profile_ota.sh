#!/bin/bash
# Build a Co Print profile OTA zip and print sha256, size, and a version.json sample.
# Does not upload anything.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
PROFILES_DIR="$ROOT_DIR/resources/profiles"
VENDOR_JSON="$PROFILES_DIR/Co Print.json"
VENDOR_DIR="$PROFILES_DIR/Co Print"
OUT_DIR="${1:-$ROOT_DIR/build/profile_ota}"
MIN_APP_VERSION="${MIN_APP_VERSION:-2.0.0}"
FILE_URL_BASE="${FILE_URL_BASE:-https://slicer-update.coprint.workers.dev/profiles/files}"
CHANGELOG="${CHANGELOG:-}"

if [ ! -f "$VENDOR_JSON" ] || [ ! -d "$VENDOR_DIR" ]; then
    echo "Error: Co Print profiles not found under $PROFILES_DIR" >&2
    exit 1
fi

PROFILE_VERSION="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["version"])' "$VENDOR_JSON")"
FORCE_RAW="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("force_update","0"))' "$VENDOR_JSON")"
FORCE_JSON="false"
if [ "$FORCE_RAW" = "1" ]; then
    FORCE_JSON="true"
fi

TMP_DIR="$(mktemp -d "${TMPDIR:-/tmp}/coprint_profile_ota.XXXXXX")"
cleanup() { rm -rf "$TMP_DIR"; }
trap cleanup EXIT

mkdir -p "$TMP_DIR/profiles" "$OUT_DIR"
cp "$VENDOR_JSON" "$TMP_DIR/profiles/Co Print.json"
cp -R "$VENDOR_DIR" "$TMP_DIR/profiles/Co Print"
find "$TMP_DIR/profiles" -name ".DS_Store" -delete

ZIP_NAME="coprint-profiles-${PROFILE_VERSION}.zip"
ZIP_PATH="$OUT_DIR/$ZIP_NAME"
FILE_URL="${FILE_URL_BASE}/${ZIP_NAME}"
rm -f "$ZIP_PATH"
(
    cd "$TMP_DIR"
    zip -qr "$ZIP_PATH" profiles
)

if command -v shasum >/dev/null 2>&1; then
    SHA256="$(shasum -a 256 "$ZIP_PATH" | awk '{print $1}')"
elif command -v sha256sum >/dev/null 2>&1; then
    SHA256="$(sha256sum "$ZIP_PATH" | awk '{print $1}')"
else
    echo "Error: shasum or sha256sum is required" >&2
    exit 1
fi

SIZE="$(wc -c < "$ZIP_PATH" | tr -d ' ')"

echo "zip: $ZIP_PATH"
echo "sha256: $SHA256"
echo "size: $SIZE"
MANIFEST_PATH="$OUT_DIR/version.json"
python3 - "$PROFILE_VERSION" "$MIN_APP_VERSION" "$FILE_URL" "$SHA256" "$SIZE" "$FORCE_JSON" "$CHANGELOG" "$MANIFEST_PATH" << 'PY'
import json, sys
manifest = {
    "vendor": "Co Print",
    "profile_version": sys.argv[1],
    "min_app_version": sys.argv[2],
    "file_url": sys.argv[3],
    "file_sha256": sys.argv[4],
    "file_size": int(sys.argv[5]),
    "force": sys.argv[6] == "true",
    "changelog": sys.argv[7],
}
text = json.dumps(manifest, indent=2, ensure_ascii=False) + "\n"
print(text, end="")
with open(sys.argv[8], "w", encoding="utf-8") as out:
    out.write(text)
PY
echo "zip: $ZIP_PATH"
echo "manifest: $MANIFEST_PATH"
