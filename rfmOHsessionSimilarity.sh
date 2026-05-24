#!/bin/bash

# Wrapper called by OpenHarness.rfm_addon.c toolbar button.
# Depends on AI.rfm_addon.c plugin being loaded (which sets
# RFM_ADDON_DIR_AI.rfm_addon.c environment variable).

ADDON_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [ -z "$RFM_ADDON_DIR_AI_rfm_addon_c" ]; then
    echo "错误: AI.rfm_addon.c 插件未加载 (RFM_ADDON_DIR_AI_rfm_addon_c 环境变量未设置)" >&2
    exit 1
fi

cd "$RFM_ADDON_DIR_AI_rfm_addon_c" || exit 1

shared_scripts/rfmAiSortAiMessagesBySimilarity.sh \
    "find ~/.openharness/data/sessions/ -name 'session-*.json' -printf '%T@ %p\n' | sort -rn | sed 's/^[0-9.]* //'" \
    "$ADDON_DIR/rfmOHshowSession.sh" \
    "$@"
