/*
 * Which guest-session ops this build uses, if any.
 *
 * Host builds: session_cmd.c, configured from the environment (the FreeBSD tier maps each op to an lklctl command).
 * PS5 builds: session_ps5.c (the loader's ml_attach + the core's control ops) when configured with -Dsession=true.
 * Returns NULL when no session is configured: ps5wl then runs as a plain compositor and Quit just ends it.
 */
#ifndef PS5WL_SESSION_OPS_H
#define PS5WL_SESSION_OPS_H

#include "session.h"

const struct ps5wl_session_ops *ps5wl_session_ops_default(void);

#endif
