/* Stock Venus in one process, no fork: upstream virglrenderer's vtest server and its render server
 * (render-server-worker=thread) run as threads of the embedding process. The only change to upstream is
 * gpu-server/stock/patches/0001 (vtest asks the embedder for the render server socket instead of forking).
 *
 *   stock-venus-host [vtest args...]   host test driver: same arguments as virgl_test_server
 */
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "render_context.h"
#include "render_server.h"
#include "vtest_server.h"

struct server_args { int fd; };

static void *render_server_thread(void *opaque)
{
   struct server_args *a = opaque;
   char fd_str[16];
   snprintf(fd_str, sizeof(fd_str), "%d", a->fd);
   free(a);
   char *argv[] = { "virgl_render_server", "--socket-fd", fd_str, NULL };
   struct render_context_args ctx_args;
   /* thread workers: render_server_main serves until the client closes and never yields a context to run here */
   const bool ok = render_server_main(3, argv, &ctx_args);
   if (!ok || ctx_args.valid)
      fprintf(stderr, "stock-venus: render server ended ok=%d context_args_valid=%d\n", ok, ctx_args.valid);
   return NULL;
}

int vtest_embed_server_fd(uint32_t version)
{
   (void)version;
   int fds[2];
   if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds))
      return -1;
   struct server_args *a = malloc(sizeof(*a));
   pthread_t thread;
   if (!a) {
      close(fds[0]);
      close(fds[1]);
      return -1;
   }
   a->fd = fds[1];
   if (pthread_create(&thread, NULL, render_server_thread, a)) {
      free(a);
      close(fds[0]);
      close(fds[1]);
      return -1;
   }
   pthread_detach(thread);
   return fds[0];
}

#ifdef STOCK_VENUS_HOST_MAIN
int main(int argc, char **argv)
{
   render_log_init();
   return vtest_main(argc, argv);
}
#endif
