#!/bin/bash
# Desktop EKA2L1 with its own HOME and drives. Never point it at a phone backup.
set -euo pipefail
umask 077
root=$(cd "$(dirname "$0")" && pwd)
base=$HOME/Developer/melonds-local
local_dir=${MELONDS_LOCAL:-$base/work}
emu_home=${EKA2L1_HOME:-${MELONDS_LOCAL:-$base}/desktop}
mkdir -p "$local_dir"
data="$emu_home/Library/Application Support/EKA2L1"
drive="$data/data/drives/e"
private="$drive/private/e23d5408"
port=${EKA2L1_PORT:-18768}
exe=${EKA2L1_EXE:-$root/../../EKA2L1/build/host/bin/EKA2L1.app/Contents/MacOS/EKA2L1}
api=http://127.0.0.1:$port/v1
post() { curl -fsS -X POST "$api/$1" -d "${2:-}"; echo; }
case ${1:-} in
  init)
    [[ ! -e "$data/data" ]] || { echo 'This HOME already has device data.' >&2; exit 1; }
    src="$2/Library/Application Support/EKA2L1"
    mkdir -p "$drive/melonds" "$data/data/drives/d"
    # Never inherit an absolute data-storage path pointing at a primary installation.
    sed 's|^data-storage:.*|data-storage: data|' "$src/config.yml" >"$data/config.yml"
    cp -R "$src"/data/{devices.yml,roms} "$data/data/"
    cp -R "$src"/data/drives/{z,c} "$data/data/drives/" ;;
  host)
    if curl -fsS "$api/devices" 2>/dev/null; then exit 0; fi
    cd "$emu_home"
    HOME=$emu_home CFFIXED_USER_HOME=$emu_home exec "$exe" --debug-control-port "$port" >host.log 2>&1 ;;
  rom) mkdir -p "$drive/melonds"; cp "$2" "$drive/melonds/game.nds" ;;
  install) post apps "$(python3 -c 'import json,os,sys; print(json.dumps({"path":os.path.abspath(sys.argv[1])}))' "$2")" ;;
  update) cp "$root/.symbian/build/cmake/e32/melonds.exe" "$drive/sys/bin/melonds.exe" ;;
  trace) mkdir -p "$private"; cp "$2" "$private/test.bin" ;;
  play)
    if [[ -f "$private/test.bin" ]]; then
      mv "$private/test.bin" "$(mktemp "$local_dir/last-trace.XXXXXXXX")"
    fi ;;
  start) post apps/0xE23D5408/launch ;;
  stop) curl -fsS -X DELETE "$api/session" ;;
  key) post input/key "{\"key\":\"$2\",\"holdMs\":${3:-180}}" ;;
  touch) post input/touch "{\"action\":\"tap\",\"x\":$2,\"y\":$3}" ;;
  shot) curl -fsS "$api/screenshot" -o "$local_dir/$2.png" ;;
  log) tail -n "${2:-30}" "$emu_home/host.log" ;;
  *) echo 'init SOURCE_HOME | host | rom FILE | install SIS | update | trace FILE | play | start | stop | key NAME [ms] | touch X Y | shot NAME | log [N]' ;;
esac
