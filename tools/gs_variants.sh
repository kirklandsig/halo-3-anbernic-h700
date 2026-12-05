#!/usr/bin/env bash
# WSL: the rectangle-list GS experiment: one traced PC run per HALO3_GLES_RECT_GS_VARIANT, printing what the first few
# geometry-shader draws do to a texel of their target.
for v in 0 1 3; do
    bash "$(dirname "$0")/pc_gles_run.sh" gsv$v 100 HALO3_RING_MB=16 HALO3_GLES_TEXTURE_MAX=512 HALO3_RESOLUTION=640x360 \
        HALO3_SHADER_PACK=$HOME/h700/glsl-work/h3_glsl.pack HALO3_GLES_TRACE=150 HALO3_GLES_RECT_GS_VARIANT=$v > /dev/null
    echo "variant $v:"
    grep "center texel\|rectangle-list" ~/h700/h3logs/gsv$v.log | sed -n 3,6p | cut -c1-140
done
