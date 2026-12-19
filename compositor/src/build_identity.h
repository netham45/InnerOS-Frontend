/* What this compositor is, for the log: every report so far had to guess the launcher, kernel and frontend of the run from the timestamps. ps5wl.c prints it as its first line and
 * fe_beacon.c again once a minute, so any log segment says which build wrote it.
 *
 *   frontend = the frontend release tag (CI: -Dbuild_version = the tag) and commit; kernel = the core (InnerOS-Kernel) tag the frontend was built against (-Dcore_tag) and the sha256 of
 *   the core blob it seals against (PS5WL_CORE_BLOB_SHA); launcher = what the launcher that started this process says in PS5WL_LAUNCHER_VERSION (it cannot be known at build time:
 *   "unknown" when the launcher does not export it). */
#ifndef PS5WL_BUILD_IDENTITY_H
#define PS5WL_BUILD_IDENTITY_H

#include <stdio.h>
#include <stdlib.h>

#ifndef PS5WL_BUILD_VERSION
#define PS5WL_BUILD_VERSION "dev"
#endif
#ifndef PS5WL_BUILD_COMMIT
#define PS5WL_BUILD_COMMIT ""
#endif
#ifndef PS5WL_CORE_TAG
#define PS5WL_CORE_TAG "unknown"
#endif
#ifndef PS5WL_CORE_BLOB_SHA
#define PS5WL_CORE_BLOB_SHA ""
#endif

/* "ps5wl identity: launcher=v0.1.184 frontend=v0.1.67-pf233 commit=9a84581d1d7941f7 kernel=v0.1.72-pf135 blob=3ecc895e4f90"; returns snprintf's length. */
static inline int ps5wl_build_identity(char *out, size_t size) {
	const char *launcher = getenv("PS5WL_LAUNCHER_VERSION");
	return snprintf(out, size, "ps5wl identity: launcher=%s frontend=%s commit=%.16s kernel=%s blob=%.12s",
		launcher != NULL && launcher[0] != '\0' ? launcher : "unknown", PS5WL_BUILD_VERSION,
		PS5WL_BUILD_COMMIT[0] != '\0' ? PS5WL_BUILD_COMMIT : "-", PS5WL_CORE_TAG, PS5WL_CORE_BLOB_SHA[0] != '\0' ? PS5WL_CORE_BLOB_SHA : "-");
}

#endif
