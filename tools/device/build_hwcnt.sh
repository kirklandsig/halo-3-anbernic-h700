#!/usr/bin/env bash
# WSL: mali_hwcnt.c for the handheld (Mali hardware counters through kbase's hwcnt reader).
exec "$(dirname "$0")/build_tool.sh" mali_hwcnt.c mali_hwcnt
