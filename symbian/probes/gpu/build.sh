#!/bin/bash
# Build the GPU probe as a SIS package for the phone.
set -euo pipefail
cd "$(dirname "$0")"
cli=${SYMBIAN_CLI:-$HOME/.venvs/symbian/bin/symbian}
python=${PYTHON:-$(dirname "$cli")/python3}
"$cli" app build --project . >/dev/null
sdk=$("$python" -c 'import json; print(json.load(open("sdk-location.json"))["sdk"])')
"$sdk/bin/cmake" --build .symbian/build/cmake --target e32/gpuprobe.exe
output=$PWD/.symbian/package
"$cli" package --project . --artifact "$PWD/.symbian/build/cmake/e32/gpuprobe.exe" --output "$output"
rm -f "$output/gpuprobe.sisx"
"$python" ../../phone_sis.py --uid 0xE23D5409 "$output/gpuprobe.sis" "$output/gpuprobe.sisx"
