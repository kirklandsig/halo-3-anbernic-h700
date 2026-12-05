#!/usr/bin/env bash
# WSL: early-depth killers in the emitted GLSL modules (glsl-work/mods1/<module>.frag|.vert):
#   tools/shader_flags.sh 740 811 ...   -> lines, discard count, gl_FragDepth writes, early_fragment_tests
cd ~/h700/glsl-work/mods1 || exit 1
for m in "$@"; do
    f=$m.frag
    [ -f "$f" ] || f=$m.vert
    printf '%s: %s lines, discard %s, gl_FragDepth %s, early_fragment_tests %s\n' "$f" "$(wc -l < "$f")" \
        "$(grep -c discard "$f")" "$(grep -c gl_FragDepth "$f")" "$(grep -c early_fragment_tests "$f")"
done
