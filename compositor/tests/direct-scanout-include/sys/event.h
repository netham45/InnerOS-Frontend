/* What backend.c needs of FreeBSD's <sys/event.h>, for direct-scanout-backend-host.c (the fake VideoOut implements the equeue). */
#ifndef PS5WL_TEST_SYS_EVENT_H
#define PS5WL_TEST_SYS_EVENT_H
struct kevent { void *ident[4]; };
#endif
