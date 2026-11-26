#ifndef PS5COMPAT_SYS_EVENT_H
#define PS5COMPAT_SYS_EVENT_H

#include <sys/types.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wgnu-include-next"
#include_next <sys/event.h>
#pragma clang diagnostic pop

#ifdef __cplusplus
extern "C" {
#endif
int kqueue1(int);
#ifdef __cplusplus
}
#endif

#endif
