#!/usr/bin/env bash
# Mesa patch 0224's host test (radv-library-samplers.c), in the build environment:
#   radv-library-samplers.sh LIB INCLUDE WORK
# LIB: libvulkan_radeon.so of the host model (env/run deps/mesa/build.sh host-model); INCLUDE: the patched Mesa's include folder; WORK: a folder for what this makes.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
lib=$(realpath "$1") include=$(realpath "$2")
mkdir -p "$3"; work=$(realpath "$3")
cat > "$work/draw.vert" <<'GLSL'
#version 460
layout(location = 0) out vec2 at;
void main() { at = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1) * 4 - 1; gl_Position = vec4(at, 0, 1); }
GLSL
cat > "$work/draw.frag" <<'GLSL'
#version 460
layout(constant_id = 0) const float scale = 1;
layout(constant_id = 1) const float lod = 0;
layout(set = 0, binding = 0) uniform texture2D picture;
layout(set = 0, binding = 1) uniform sampler own;
layout(set = 0, binding = 2) uniform sampler2D both;
layout(location = 0) in vec2 at;
layout(location = 0) out vec4 colour;
void main() { colour = textureLod(sampler2D(picture, own), at, lod) * scale + textureLod(both, at, 0); }
GLSL
for stage in vert frag; do glslangValidator -V --target-env vulkan1.3 -o "$work/draw.$stage.spv" "$work/draw.$stage" > /dev/null; done
"${CC:-cc}" -O1 -g -Wall -Wextra -Werror -rdynamic -I "$include" "$here/radv-library-samplers.c" -o "$work/radv-library-samplers" -ldl
"$work/radv-library-samplers" "$lib" "$work/draw.vert.spv" "$work/draw.frag.spv"
