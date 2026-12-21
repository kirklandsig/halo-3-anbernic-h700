#!/usr/bin/env bash
# Copy the publishable part of the project into the public repository's working tree and run the publish gate.
#   tools/publish_sync.sh [REPO_DIR]     (default: publish/halo-3-anbernic-h700 beside tools/)
# Only an allow-list goes: the backend sources (src/), the tools (without the game-derived shader files in
# tools/device), the renderer design note. The repository's own documents (README, docs/, llms.txt, ...) are edited
# there. The private word list (publish_private.txt at the project root) is never copied.
set -euo pipefail
project=$(cd "$(dirname "$0")/.." && pwd)
repo=${1:-$project/publish/halo-3-anbernic-h700}
[ -d "$repo/.git" ] || { echo "not a git working tree: $repo" >&2; exit 1; }

rm -rf "$repo/src" "$repo/tools"
mkdir -p "$repo/src" "$repo/tools/device" "$repo/tools/glsl_check" "$repo/tools/tests" "$repo/docs"
cp "$project"/src/*.cpp "$project"/src/*.h "$project"/src/*.inc "$repo/src/"
# the sound engine (src/audio/) and the main-thread changes patch_arm64.py applies last (src/game_cpu.diff)
mkdir -p "$repo/src/audio"
for f in xaudio_engine.cpp xma_decoder.c waves_bypass.c xaudio_dsp.c xaudio_dsp.h; do # (the five patch_arm64.py reads)
    cp "$project/src/audio/$f" "$repo/src/audio/" || { echo "missing src/audio/$f" >&2; exit 1; }
done
cp "$project/src/game_cpu.diff" "$repo/src/"
for f in "$project"/tools/*.py "$project"/tools/*.sh; do cp "$f" "$repo/tools/"; done
for f in "$project"/tools/glsl_check/* "$project"/tools/tests/*; do # files only (no __pycache__)
    if [ -f "$f" ]; then cp "$f" "$repo/tools/$(basename "$(dirname "$f")")/"; fi
done
for f in "$project"/tools/device/*; do
    case "$f" in
        *.comp|*.vert|*.frag) ;; # shaders translated from the game: never published
        *) if [ -f "$f" ]; then cp "$f" "$repo/tools/device/"; fi ;;
    esac
done
cp "$project/documentation/gles-renderer.md" "$repo/docs/GLES-RENDERER.md"

python "$project/tools/publish_gate.py" "$repo" "$project/publish_private.txt"
