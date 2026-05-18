#!/bin/bash
# rfmOHmemory2json.sh → delegates to rfmOHmemory2json.py (uses OH src).
exec python3 "${0%.sh}.py" "$@"
