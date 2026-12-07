#!/bin/sh
set -eu
caller=$(pwd)
cd "$(dirname "$0")/.."
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
compile() {
  if [ "${HOST_SANITIZE:-0}" = 1 ]; then
    set -- -fsanitize=address,undefined -fno-sanitize-recover=all "$@"
  fi
  "${CC:-cc}" -std=c11 -Wall -Wextra -Werror "$@"
}
compile -Itests/sdk -Imain -Icomponents/corejson/include \
  tests/host.c main/feed_session.c main/fleet.c main/ws_message.c \
  components/corejson/core_json.c -lm -o "$tmp/host"
(cd "$caller" && "$tmp/host" "$@")
if [ "$#" -eq 0 ]; then
  case "$(uname -s)" in
    Darwin) strip=-Wl,-dead_strip ;;
    *) strip=-Wl,--gc-sections ;;
  esac
  compile -ffunction-sections -fdata-sections "$strip" -Itests/sdk -Imain \
    -Icomponents/corejson/include tests/display-host.c main/fleet.c \
    components/corejson/core_json.c -lm -o "$tmp/display"
  if [ -n "${DISPLAY_FRAMES_DIR:-}" ]; then
    (cd "$tmp" && ./display --render)
    python3 ../preview/frames-to-png.py "$tmp" "$DISPLAY_FRAMES_DIR"
  else
    "$tmp/display"
  fi
fi
