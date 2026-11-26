/* Link proof: the stock vrend API and render server entry are linkable together. */
#include <stddef.h>
#include <stdint.h>
#include <sys/uio.h>
#include "virglrenderer.h"
#include "render_context.h"
#include "render_server.h"

int main(int argc, char **argv)
{
    uint32_t ver = 0, size = 0;
    struct render_context_args args;
    virgl_renderer_get_cap_set(4 /* VENUS */, &ver, &size);
    virgl_renderer_get_cap_set(2 /* VIRGL2 */, &ver, &size);
    (void)render_server_main(argc, argv, &args);
    return virgl_renderer_init(NULL, 0, NULL);
}
