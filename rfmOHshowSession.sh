#!/bin/bash

python3 -c "
import json
d = json.load(open('$1'))
for m in d['messages']:
    for c in m['content']:
        if c['type'] == 'text' and c['text'].strip():
            print(f'[{m[\"role\"]}] {c[\"text\"]}')
"
