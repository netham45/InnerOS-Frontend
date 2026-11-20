#ifndef PS5WL_SESSION_START_ASYNC_H
#define PS5WL_SESSION_START_ASYNC_H

struct wl_event_loop;
struct ps5wl_session;
struct ps5wl_session_start_job;

typedef void (*ps5wl_session_started_fn)(void *data, int result);

/* Only the worker touches the session until the main-loop completion callback.
 * The Wayland loop stays live (including the PS5 video watchdog heartbeat).
 * A separate, hard-bounded safety phase protects a worker stuck in the core. */
struct ps5wl_session_start_job *ps5wl_session_start_async(
    struct wl_event_loop *loop, struct ps5wl_session *session,
    ps5wl_session_started_fn started, void *started_data);

/* Join before destroying the session; a production startup watchdog bounds
 * a stuck PS5 worker, and no Wayland objects are touched from that worker. */
void ps5wl_session_start_job_destroy(struct ps5wl_session_start_job *job);

#endif
