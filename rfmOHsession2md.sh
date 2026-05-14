#!/bin/bash
# rfmOHsession2md.sh - 从 rfmOHshowSession.sh 输出提取用户消息，生成 markdown
# 用法: ./rfmOHshowSession.sh <session.json> | ./rfmOHsession2md.sh

echo "# User"
echo ""

while IFS= read -r line; do
    if [[ "$line" == "[user] "* ]]; then
        echo "${line#"[user] "}"
        echo ""
    elif [[ "$line" == "[cwd] "* ]]; then
        cwd="${line#"[cwd] "}"
    elif [[ "$line" == "[session_id] "* ]]; then
        sid="${line#"[session_id] "}"
    fi
done

if [ -n "${cwd:-}" ]; then
    echo "# cwd"
    echo ""
    echo "$cwd"
    echo ""
fi

if [ -n "${sid:-}" ]; then
    echo "# session-id"
    echo ""
    echo "$sid"
    echo ""
fi
