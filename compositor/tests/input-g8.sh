#!/bin/sh
# G8 host tests: native input path, guest pointer routing, touchpad mapping. Each prints PASS.
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
if [ "${PS5WL_BUILD_ENV:-}" != 1 ]; then exec "$ROOT/env/run" sh "$0" "$@"; fi
T=$ROOT/build/host-tests/input
mkdir -p "$T"
cc -std=gnu11 -O2 -Wall -Wextra -Werror -o "$T/guest-pointer-route" "$ROOT/compositor/tests/guest-pointer-route.c" "$ROOT/compositor/src/guest_pointer.c" -lm
"$T/guest-pointer-route"
cc -std=gnu11 -O2 -Wall -Wextra -Werror -I"$ROOT/compositor/src/backend/ps5" -o "$T/pad-touchpad-model" "$ROOT/compositor/tests/pad-touchpad-model.c" "$ROOT/compositor/src/backend/ps5/pad_events.c"
"$T/pad-touchpad-model"
sh "$ROOT/compositor/tests/input-path-host.sh"
