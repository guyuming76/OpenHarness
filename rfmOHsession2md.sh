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
    elif [[ "$line" == "[time] "* ]]; then
        time="${line#"[time] "}"
    elif [[ "$line" == "[message_count] "* ]]; then
        msgcount="${line#"[message_count] "}"
    elif [[ "$line" == "[input_tokens] "* ]]; then
        input_tokens="${line#"[input_tokens] "}"
    elif [[ "$line" == "[output_tokens] "* ]]; then
        output_tokens="${line#"[output_tokens] "}"
    fi
done

if [ -n "${time:-}" ]; then
    echo "# time"
    echo ""
    echo "$time"
    echo ""
fi

if [ -n "${msgcount:-}" ]; then
    echo "# msg"
    echo ""
    echo "$msgcount"
    echo ""
fi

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

if [ -n "${input_tokens:-}" ]; then
    echo "# in-tk"
    echo ""
    echo "$input_tokens"
    echo ""
fi

if [ -n "${output_tokens:-}" ]; then
    echo "# out-tk"
    echo ""
    echo "$output_tokens"
    echo ""
fi
