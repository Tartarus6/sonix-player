#!/bin/sh
set -eu

if [ "$#" -ne 1 ]; then
    echo "usage: $0 SYSTEM_INFO_JSON" >&2
    exit 2
fi

python3 - "$1" <<'PY'
import json
import sys

path = sys.argv[1]
with open(path, "r", encoding="utf-8") as f:
    data = json.load(f)

os_key = None
for key in data:
    if key.lower() == "os_version":
        os_key = key
        break
if os_key is None:
    print("apply-dev-version: OS_version key not found", file=sys.stderr)
    sys.exit(1)

version = data[os_key]
if not isinstance(version, str) or not version:
    print("apply-dev-version: OS_version must be a non-empty string", file=sys.stderr)
    sys.exit(1)

if version.endswith("-dev") or "-dev." in version:
    pass
elif version.startswith("v"):
    data[os_key] = version[1:] + "-dev"
else:
    data[os_key] = version + "-dev"

with open(path, "w", encoding="utf-8") as f:
    json.dump(data, f, indent=4)
    f.write("\n")
PY
