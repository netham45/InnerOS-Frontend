#ifndef PS5WL_GPU_TIMELINE_H
#define PS5WL_GPU_TIMELINE_H

#include <stdint.h>

void ps5wl_gpu_timeline_prepare(void);
void ps5wl_gpu_timeline_tick(void);
void ps5wl_gpu_timeline_finish(void);
/* After Mesa contexts drain, close the JSON stream and join its relay. */
void ps5wl_gpu_timeline_shutdown(void);
uint64_t ps5wl_gpu_timeline_begin(void);
void ps5wl_gpu_timeline_gl_end(uint64_t start, const char *name);
void ps5wl_gpu_timeline_vk_end(uint64_t start, const char *name);
void ps5wl_gpu_timeline_record(char kind, const char *name, unsigned ctx, unsigned arg, uint64_t start, uint64_t end);
void *ps5wl_gpu_timeline_scope_begin(const char *name);
void ps5wl_gpu_timeline_scope_end(void *scope);

#endif
