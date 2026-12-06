#!/bin/sh
# Wrapper: ./read_result.sh               -> sunxi-fel ver + sunxi-fel read 0xAC00 0x880 result.bin, then decode
#          ./read_result.sh --print-only  -> only print the commands
#          ./read_result.sh --dump FILE   -> decode a saved dump offline
exec python3 -I "$(dirname "$0")/read_result.py" "$@"
