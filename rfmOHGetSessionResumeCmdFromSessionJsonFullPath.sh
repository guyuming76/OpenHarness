#!/bin/bash
# Usage: ./rfmOHGetSessionResumeCmdFromSessionJsonFullPath.sh <session-json-full-path>
# Examples:
#   ./rfmOHGetSessionResumeCmdFromSessionJsonFullPath.sh \
#     .../sessions/rfm1-2f773f49d7fe/session-1ffb05803973.json
#   → oh --cwd /home/guyuming/rfm1 --resume 1ffb05803973
#
#   ./rfmOHGetSessionResumeCmdFromSessionJsonFullPath.sh \
#     .../sessions/OpenHarness-9ac4b91984d2/latest.json
#   → oh --cwd /home/guyuming/OpenHarness --continue

set -euo pipefail

if [ $# -ne 1 ]; then
    echo "Usage: $0 <session-json-full-path>" >&2
    exit 1
fi

json_path="$1"

if [ ! -f "$json_path" ]; then
    echo "Error: file not found: $json_path" >&2
    exit 1
fi

addon_dir=$(dirname "$0")

python3.13 -c "
import json, sys, os

json_path = '$json_path'
_ADDON_DIR = '$addon_dir'

with open(json_path) as f:
    data = json.load(f)

cwd = data.get('cwd', '')
sid = data.get('session_id', '')

if not cwd or not sid:
    print('Error: cwd or session_id missing in JSON', file=sys.stderr)
    sys.exit(1)

if os.path.basename(json_path) == 'latest.json':
    print(f'uv run --directory {_ADDON_DIR} oh --cwd {cwd} --continue')
else:
    print(f'uv run --directory {_ADDON_DIR} oh --cwd {cwd} --resume {sid}')
"
