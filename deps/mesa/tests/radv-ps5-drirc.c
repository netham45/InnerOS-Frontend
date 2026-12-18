/* Patch 0100/0102 host test: the engine matches of 00-radv-defaults.conf that set vk_zero_vram, which radv_init_dri_options() repeats as a guard (Mesa
 * 26.2's static driconf already applies them), and the wiring: the guard under RADV_PS5, the startup line saying what the table set, and the descriptor pool always created zeroed on the console.
 * Run the full ordered Mesa prepare first, then from the frontend root, on kvmhost:
 *    cc -O1 -Wall -Werror -I build/mesa/sources/mesa-26.2.0/src/amd/vulkan/winsys/ps5 \
 *       -DMESA_SRC=\"build/mesa/sources/mesa-26.2.0\" deps/mesa/tests/radv-ps5-drirc.c -o /tmp/radv-ps5-drirc && /tmp/radv-ps5-drirc */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "radv_ps5_drirc.h"

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

static char *
slurp(const char *path)
{
   FILE *f = fopen(path, "rb");
   CHECK(f);
   fseek(f, 0, SEEK_END);
   long n = ftell(f);
   fseek(f, 0, SEEK_SET);
   char *text = malloc((size_t)n + 1);
   CHECK(text && fread(text, 1, (size_t)n, f) == (size_t)n);
   text[n] = 0;
   fclose(f);
   return text;
}

/* The text between the first `from` and the next `to` after it. */
static char *
between(const char *text, const char *from, const char *to)
{
   const char *a = strstr(text, from);
   CHECK(a);
   const char *b = strstr(a, to);
   CHECK(b);
   char *out = malloc((size_t)(b - a) + 1);
   memcpy(out, a, (size_t)(b - a));
   out[b - a] = 0;
   return out;
}

int
main(void)
{
   /* The engines of the conf file with vk_zero_vram: "vkd3d" (regex search, so a longer name holding it matches too), "^UnrealEngine" (prefix) and
    * "Quantic Dream Engine". Every other engine, and no engine at all, keep the default (off). */
   CHECK(radv_ps5_engine_zero_vram("vkd3d"));
   CHECK(radv_ps5_engine_zero_vram("vkd3d-proton"));
   CHECK(radv_ps5_engine_zero_vram("UnrealEngine"));
   CHECK(radv_ps5_engine_zero_vram("UnrealEngine4.27"));
   CHECK(radv_ps5_engine_zero_vram("Quantic Dream Engine"));
   CHECK(!radv_ps5_engine_zero_vram(NULL));
   CHECK(!radv_ps5_engine_zero_vram(""));
   CHECK(!radv_ps5_engine_zero_vram("DXVK"));
   CHECK(!radv_ps5_engine_zero_vram("mesa zink"));
   CHECK(!radv_ps5_engine_zero_vram("MyUnrealEngine")); /* "^UnrealEngine" is anchored */
   CHECK(!radv_ps5_engine_zero_vram("vkd2d"));

   /* The wiring, read from the patched sources (when the tree is there). */
#ifdef MESA_SRC
   char *instance = slurp(MESA_SRC "/src/amd/vulkan/radv_instance.c");
   char *init = between(instance, "radv_init_dri_options(struct radv_instance *instance)", "\nbool\n");
   CHECK(strstr(init, "#ifdef RADV_PS5"));
   CHECK(strstr(init, "radv_ps5_engine_zero_vram(instance->vk.app_info.engine_name)"));
   CHECK(strstr(init, "drirc->debug.zero_vram = true;"));
   CHECK(strstr(init, "radv/ps5: drirc engine=%s app=%s zero_vram=%d driconf=%d"));
   /* The driconf value is read before the guard can change it. */
   CHECK(strstr(init, "const bool zero_vram_driconf = drirc->debug.zero_vram;") < strstr(init, "drirc->debug.zero_vram = true;"));
   CHECK(strstr(init, "(int)zero_vram_driconf"));
   CHECK(strstr(instance, "#include \"winsys/ps5/radv_ps5_drirc.h\""));
   /* After the parse, so the application-level option cannot switch it back off. */
   CHECK(strstr(init, "radv_parse_dri_options") < strstr(init, "radv_ps5_engine_zero_vram"));

   char *pool = slurp(MESA_SRC "/src/amd/vulkan/radv_descriptor_pool.c");
   char *flags = between(pool, "enum radeon_bo_flag flags = RADEON_FLAG_NO_INTERPROCESS_SHARING | RADEON_FLAG_READ_ONLY", "radv_bo_create(");
   CHECK(strstr(flags, "#ifdef RADV_PS5"));
   const char *ps5 = strstr(flags, "#ifdef RADV_PS5");
   const char *other = strstr(flags, "#else");
   CHECK(other && ps5 < other);
   char *ps5_branch = malloc((size_t)(other - ps5) + 1);
   memcpy(ps5_branch, ps5, (size_t)(other - ps5));
   ps5_branch[other - ps5] = 0;
   CHECK(strstr(ps5_branch, "flags |= RADEON_FLAG_ZERO_VRAM;") && !strstr(ps5_branch, "radv_device_should_clear_vram"));
   CHECK(strstr(other, "radv_device_should_clear_vram(device)")); /* the other platforms keep the conditional */
#endif

   puts("ok");
   return 0;
}
