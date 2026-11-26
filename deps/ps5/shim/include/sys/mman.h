#ifndef PS5COMPAT_SYS_MMAN_H
#define PS5COMPAT_SYS_MMAN_H

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wgnu-include-next"
#include_next <sys/mman.h>
#pragma clang diagnostic pop

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002U
#endif

#ifdef __cplusplus
extern "C" {
#endif
int memfd_create(const char *, unsigned int);
#ifdef __cplusplus
}
#endif

#endif
