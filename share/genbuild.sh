#!/bin/sh

if [ $# -gt 0 ]; then
    FILE="$1"
    shift
else
    echo "Usage: $0 <filename>"
    exit 1
fi

TIME="$(date "+%Y-%m-%d %H:%M:%S %Z")"
echo "#define BUILD_DESC \"v1.1.1.1XM\"" >"$FILE"
echo "#define BUILD_DATE \"$TIME\"" >>"$FILE"
