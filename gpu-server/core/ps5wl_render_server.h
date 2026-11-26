/* Runs the stock virglrenderer render server (server/render_server.c, built from the pinned 1.2.0 tree, unmodified) on the calling
 * thread, as the thread body of an in-process server: the library's own `main` of the render-server executable is not linked. */
#ifndef PS5WL_RENDER_SERVER_H
#define PS5WL_RENDER_SERVER_H

#include <stdbool.h>

/* Serves the SOCK_SEQPACKET connection `socket_fd` (one client; the server owns and closes the descriptor) until the client closes it
 * or a protocol error ends it: render_server_main(--socket-fd=N) with the worker threads of the thread-worker build. Returns the
 * stock result (true = orderly end).
 *
 * The stock server parses its options with getopt_long, whose state is process-global; ps5wl_render_server_run serialises server starts itself (a lock held until getopt_long consumed the option), so callers need not. */
bool ps5wl_render_server_run(int socket_fd);

#endif
