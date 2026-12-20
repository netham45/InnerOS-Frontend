/* The import service: blocking work for guest scanout images (gpud's scanout_acquire/release, sceKernelMapDirectMemory/Munmap, descriptor
 * validation) runs on a thread of its own, so the wlroots thread never waits for gpud's locks or the kernel's VM lock (docs: compositor main-loop
 * report, C4).
 *
 * submit() queues {work, done, job}: `work` runs on the service thread, in submission order; `done` runs later on the thread that calls
 * ps5_import_svc_dispatch (the wlroots thread, woken through ps5_import_svc_event_fd registered on its loop).  The queue is a short
 * mutex-guarded ring (nothing waits while holding it); the job is owned by the submitter, which must not touch it between submit and done.
 * Host-tested by compositor/tests/import-service-host.c. */
#ifndef PS5WL_IMPORT_SERVICE_H
#define PS5WL_IMPORT_SERVICE_H

#include <stdbool.h>

struct ps5_import_svc;

struct ps5_import_svc *ps5_import_svc_create(void (*thread_init)(void));
/* False when the ring is full or the service is stopped: the caller does the work inline. done may be NULL (fire and forget). */
bool ps5_import_svc_submit(struct ps5_import_svc *svc, void (*work)(void *job), void (*done)(void *job), void *job);
int ps5_import_svc_event_fd(const struct ps5_import_svc *svc);
/* Completion thread: drains the eventfd and runs every finished job's done. Returns how many. */
unsigned ps5_import_svc_dispatch(struct ps5_import_svc *svc);
/* Jobs queued or running (not yet dispatched). Any thread. */
unsigned ps5_import_svc_outstanding(const struct ps5_import_svc *svc);
/* Runs every queued job, joins the thread. Completions stay queued for ps5_import_svc_dispatch. Later submits fail. */
void ps5_import_svc_stop(struct ps5_import_svc *svc);
void ps5_import_svc_destroy(struct ps5_import_svc *svc);

#endif
