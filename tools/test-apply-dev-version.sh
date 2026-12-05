#!/bin/sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
APPLY="$ROOT/tools/apply-dev-version.sh"
TMP=${TMPDIR:-/tmp}/test-apply-dev-version.$$
mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT

fail() { echo "test-apply-dev-version: $*" >&2; exit 1; }

cat > "$TMP/system-info.json" <<'EOF'
{"device-name":"HiBy R1","OS_version":"1.3.1","build_version":"x"}
EOF

sh "$APPLY" "$TMP/system-info.json" || fail "apply failed"
grep -q '"OS_version"[[:space:]]*:[[:space:]]*"1.3.1-dev"' "$TMP/system-info.json" || fail "OS_version not marked -dev"

sh "$APPLY" "$TMP/system-info.json" || fail "second apply failed"
grep -q '"OS_version"[[:space:]]*:[[:space:]]*"1.3.1-dev"' "$TMP/system-info.json" || fail "OS_version got duplicate -dev"
! grep -q '1.3.1-dev-dev' "$TMP/system-info.json" || fail "duplicate -dev"

echo "test-apply-dev-version: ok"
