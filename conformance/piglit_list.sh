#!/bin/sh
# piglit_list.sh PROFILE [REGEX]: name<TAB>command for a piglit profile (quick | all | ...) with the surfaceless EGL platform.
# Host python (needs mako/numpy for generated tests); run after setup.sh built piglit.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT/build/conformance/piglit-build"
PIGLIT_PLATFORM=surfaceless_egl python3 ../piglit/piglit-print-commands.py --format "$(printf '{name}\t{command}')" ${2:+-t "$2"} "../piglit/tests/${1:-quick}.py" 2>/dev/null
