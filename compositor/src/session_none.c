/* PS5 build without -Dsession=true: no guest session, ps5wl is a plain compositor (the 12 GiB direct-memory app of the
 * display-only tiers).  The host build's ops live in session_cmd.c, the session build's in session_ps5.c. */
#if defined(PS5WL_PS5) && !(defined(PS5WL_SESSION) && PS5WL_SESSION)

#include <stddef.h>

#include "session_ops.h"

const struct ps5wl_session_ops *ps5wl_session_ops_default(void) {
	return NULL;
}

#endif
