#!/usr/bin/env bash
# WSL: the operations of a HALO3_GLES_TRACE frame other than the draws themselves (passes, copies, uploads, helpers,
# queries), each run of draws between them collapsed to a count, and the draws sampling a current attachment.
#   tools/trace_ops.sh ~/h700/h3logs/trace1.log
log=${1:-$HOME/h700/h3logs/trace1.log}
grep '^gles: trace' "$log" | grep -v 'trace   attr' | awk '
    /trace (draw|indexed) / { draws++; if (index($0, "(ATTACHED)")) attached++; next }
    { if (draws) { printf "    %d draws%s\n", draws, attached ? sprintf(" (%d sampling an attachment)", attached) : ""; draws = 0; attached = 0 }
      print substr($0, 1, 170) }
    END { if (draws) printf "    %d draws\n", draws }'
