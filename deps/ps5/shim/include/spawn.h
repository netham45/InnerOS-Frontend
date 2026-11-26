#ifndef PS5COMPAT_SPAWN_H
#define PS5COMPAT_SPAWN_H

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wgnu-include-next"
#include_next <spawn.h>
#pragma clang diagnostic pop

#ifdef __cplusplus
extern "C" {
#endif
int posix_spawn_file_actions_addclosefrom_np(posix_spawn_file_actions_t *, int);
#ifdef __cplusplus
}
#endif

#endif
