#!/bin/bash
# Build the CPU probe as a SIS package for the phone.
set -euo pipefail
cd "$(dirname "$0")"
cli=${SYMBIAN_CLI:-$HOME/.venvs/symbian/bin/symbian}
python=${PYTHON:-$(dirname "$cli")/python3}
"$cli" app build --project . >/dev/null
sdk=$("$python" -c 'import json; print(json.load(open("sdk-location.json"))["sdk"])')
"$sdk/bin/cmake" --build .symbian/build/cmake --target e32/cpuprobe.exe
output=$PWD/.symbian/package
"$cli" package --project . --artifact "$PWD/.symbian/build/cmake/e32/cpuprobe.exe" --output "$output"
rm -f "$output/cpuprobe.sisx"
"$python" ../../phone_sis.py --uid 0xE23D540A "$output/cpuprobe.sis" "$output/cpuprobe.sisx"
