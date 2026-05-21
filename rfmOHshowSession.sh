#!/bin/bash

python3 -c "
import json
from datetime import datetime

d = json.load(open('$1'))
for m in d['messages']:
    for c in m['content']:
        if c['type'] == 'text' and c['text'].strip():
            print(f'[{m[\"role\"]}] {c[\"text\"]}')
print(f'[cwd] {d.get(\"cwd\", \"\")}')
print(f'[session_id] {d.get(\"session_id\", \"\")}')

# time with hours:minutes
ts = d.get('created_at', 0)
if ts:
    time_str = datetime.fromtimestamp(ts).strftime('%Y-%m-%d %H:%M')
    print(f'[time] {time_str}')

# message count
mc = d.get('message_count', len(d.get('messages', [])))
print(f'[message_count] {mc}')

# token usage (single aggregate per session file)
usage = d.get('usage', {})
print(f'[input_tokens] {usage.get(\"input_tokens\", 0)}')
print(f'[output_tokens] {usage.get(\"output_tokens\", 0)}')
"