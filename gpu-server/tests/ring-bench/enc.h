#include <stdint.h>
#include <stddef.h>
size_t enc_alloc(uint8_t *buf, uint64_t dev, uint64_t pool, uint64_t layout, uint64_t set);
size_t enc_reset(uint8_t *buf, uint64_t dev, uint64_t pool);
size_t enc_update(uint8_t *buf, uint64_t dev, uint64_t set, unsigned kind, uint64_t res);
