#!/usr/bin/env bash
# Copies the build into the game's plugins folder (loaded by Ultimate ASI Loader).
# REMIX_DLL: the remix.dll to use, as the game sees it (a Z:\ path under Proton).
set -euo pipefail
cd "$(dirname "$0")"
GAME=${GAME:-"$HOME/.local/share/Steam/steamapps/common/METAL GEAR RISING REVENGEANCE"}
REMIX_DLL=${REMIX_DLL:-'Z:\home\cr\OpenRemix\_work\dist\windows-lean\openremix\remix.dll'}
mkdir -p "$GAME/plugins/MGRRemix"
cp --remove-destination _work/build/x86/MGRRemix.asi "$GAME/plugins/"
cp --remove-destination _work/build/x64/mgrr_host.exe "$GAME/plugins/MGRRemix/"
if [ ! -e "$GAME/plugins/MGRRemix/MGRRemix.ini" ]; then
  printf '[MGRRemix]\r\n; 0 leaves the game untouched\r\nEnabled=1\r\n; raster or pathtrace\r\nBackend=raster\r\n; how the output window is tied to the game window: transient, child or popup\r\nWindow=transient\r\nRemixDll=%s\r\n' "$REMIX_DLL" \
    > "$GAME/plugins/MGRRemix/MGRRemix.ini"
fi
echo "installed to $GAME/plugins"
