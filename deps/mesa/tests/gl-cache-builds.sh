#!/bin/sh
# gl-cache-builds.sh SRC BUILD INSTALL OUT: three builds of one patched Mesa, and what each makes of a GL program the first one stored.
#
#   A  SRC as it is                                                                      it takes its own binary
#   B  other code in Zink's screen, context, batches, shader deletion and in the state   the same id: it takes A's binary, and compiles the same
#      tracker's texture code, as our releases change it
#   C  another NIR option of Zink                                                        another id: it refuses A's binary, and compiles something else
#
# SRC: a Mesa tree with deps/mesa/patches (it is edited and put back); BUILD: its configured host build with -Dshader-cache=enabled (Zink); INSTALL: where that build is installed.
set -eu
here=$(cd "$(dirname "$0")" && pwd) src=$(cd "$1" && pwd) build=$(cd "$2" && pwd) install=$(cd "$3" && pwd)
rm -rf "$4"; mkdir -p "$4"; out=$(cd "$4" && pwd)
z=src/gallium/drivers/zink
files="$z/zink_types.h $z/zink_screen.c $z/zink_batch.c $z/zink_compiler.c src/mesa/state_tracker/st_cb_texture.c"
for f in $files; do mkdir -p "$out/orig/$(dirname "$f")"; cp -p "$src/$f" "$out/orig/$f"; done
restore() { for f in $files; do cmp -s "$out/orig/$f" "$src/$f" || cp "$out/orig/$f" "$src/$f"; done; }
trap restore EXIT
edit() { # file, text before, text after it
    python3 - "$src/$1" "$2" "$3" <<'P'
import sys
path, old, new = sys.argv[1:]
text = open(path).read()
if text.count(old) != 1:
    sys.exit('%s: %d times: %s' % (path, text.count(old), old))
open(path, 'w').write(text.replace(old, new))
P
}
${CC:-cc} -O1 -Wall -Wextra -Werror -I"$install/include" -o "$out/client" "$here/gl-cache-builds.c" -L"$install/lib" -lEGL -lGLESv2
variant() {
    id=$(python3 "$here/../cache_id.py" "$src" host | cut -d' ' -f2)
    meson configure "$build" "-Dzink-build-id=$id"
    ninja -C "$build" > "$out/$1.log" || { grep -m10 -A5 'error:' "$out/$1.log"; exit 1; }
    mkdir -p "$out/$1"
    cp "$build"/src/gallium/targets/dri/libgallium-*.so "$out/$1/"
    echo "$id" > "$out/$1/id"
}
client() { # build, mode
    rm -rf "$out/cache"; mkdir "$out/cache"
    env LD_LIBRARY_PATH="$out/$1:$install/lib" XDG_CACHE_HOME="$out/cache" MESA_SHADER_CACHE_DISABLE=false EGL_PLATFORM=surfaceless MESA_LOADER_DRIVER_OVERRIDE=zink \
        GALLIUM_DRIVER=zink LIBGL_ALWAYS_SOFTWARE=true VK_DRIVER_FILES="$install/share/vulkan/icd.d/lvp_icd.x86_64.json" "$out/client" "$2" "$out/program"
}
variant A
edit $z/zink_types.h 'struct zink_screen {
   struct pipe_screen base;
' 'struct zink_screen {
   struct pipe_screen base;
   unsigned other_release[4];
'
edit $z/zink_screen.c '
zink_destroy_screen(struct pipe_screen *pscreen)
{
' '
zink_destroy_screen(struct pipe_screen *pscreen)
{
   zink_screen(pscreen)->other_release[0]++;
'
edit $z/zink_compiler.c '
zink_shader_free(struct zink_screen *screen, struct zink_shader *shader)
{
' '
zink_shader_free(struct zink_screen *screen, struct zink_shader *shader)
{
   p_atomic_inc(&screen->other_release[1]);
'
printf '\nunsigned zink_other_release(struct zink_screen *screen);\nunsigned zink_other_release(struct zink_screen *screen) { return screen->other_release[1]; }\n' >> "$src/$z/zink_batch.c"
printf '\nunsigned st_other_release(void);\nunsigned st_other_release(void) { return 1; }\n' >> "$src/src/mesa/state_tracker/st_cb_texture.c"
variant B
restore
edit $z/zink_compiler.c '      .lower_flrp32 = true,
' '      .lower_flrp32 = false,
'
variant C
client A save
bad=0
expect() { got=$(client "$1" load); echo "$1: id $(cat "$out/$1/id") $got"; [ "$got" = "$2" ] || bad=1; }
expect A 'stored=taken compiled=same'
expect B 'stored=taken compiled=same'
expect C 'stored=refused compiled=other'
[ "$(cat "$out/A/id")" = "$(cat "$out/B/id")" ] && ! cmp -s "$out"/A/libgallium-*.so "$out"/B/libgallium-*.so || { echo 'A and B: not two builds of one id'; bad=1; }
[ $bad = 0 ] && echo 'gl-cache-builds: PASS'
exit $bad
