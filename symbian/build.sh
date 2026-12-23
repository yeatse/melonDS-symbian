#!/bin/bash
# Build with the project's selected SDK and publish the large-heap E32 image.
set -euo pipefail
cd "$(dirname "$0")"
cli=${SYMBIAN_CLI:-$HOME/.venvs/symbian/bin/symbian}
python=${PYTHON:-$(dirname "$cli")/python3}
if [[ ! -f sdk-location.json ]]; then
  "$python" - "${SYMBIAN_SDK:-$HOME/symbian-sdk}" <<'PYTHON'
import json, pathlib, sys
sdk = pathlib.Path(sys.argv[1]).resolve()
if not (sdk / "bin" / "symbian-native").is_file():
    sys.exit("Set SYMBIAN_SDK to the installed SDK directory")
with open("sdk-location.json", "x") as out:
    json.dump({"sdk": str(sdk), "python": sys.executable}, out, indent=2)
PYTHON
fi
if [[ ${1:-} != --package-only ]]; then
  "$cli" app build --project .
fi
# The CLI builds the ELF and converts its own copy using default (small)
# heap/stack limits. Explicitly request the configured publisher target.
sdk=$("$python" -c 'import json; print(json.load(open("sdk-location.json"))["sdk"])')
"$sdk/bin/cmake" --build .symbian/build/cmake --target e32/melonds.exe
exe=$PWD/.symbian/build/cmake/e32/melonds.exe
"$python" - "$exe" <<'PYTHON'
import struct, sys
with open(sys.argv[1], "rb") as source:
    header = source.read(68)
if (header[16:20] != b"EPOC" or struct.unpack_from("<I", header, 8)[0] != 0xE23D5408 or
        struct.unpack_from("<II", header, 60) != (128 << 20, 512 << 10)):
    sys.exit("Unexpected E32 UID, heap or stack")
PYTHON
output=$PWD/.symbian/package
"$cli" package --project . --artifact "$exe" --output "$output"
work=$(mktemp -d "$output/phone.XXXXXXXX")
trap 'rm -f "$work/melonds.sisx"; rmdir "$work"' EXIT
"$python" phone_sis.py "$output/melonds.sis" "$work/melonds.sisx"
mv "$work/melonds.sisx" "$output/melonds.sisx"
echo "$output/melonds.sisx"
