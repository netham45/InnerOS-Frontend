#include <stdint.h>
#include <stddef.h>
size_t enc_alloc(uint8_t *buf, uint64_t dev, uint64_t pool, uint64_t layout, uint64_t set);
size_t enc_reset(uint8_t *buf, uint64_t dev, uint64_t pool);
/* The resources an update names: res is an index; its buffer is ENC_BUFFER + res, its four samplers ENC_SAMPLER + res .. + 3, its four views ENC_VIEW + res .. + 3. */
#define ENC_BUFFER 20000
#define ENC_SAMPLER 40000
#define ENC_VIEW 60000
size_t enc_update(uint8_t *buf, uint64_t dev, uint64_t set, unsigned kind, uint64_t res);
size_t enc_create_compute(uint8_t *buf, uint32_t flags, uint64_t dev, uint64_t cache, uint64_t layout, uint64_t module, uint64_t pipeline);
size_t enc_destroy_pipeline(uint8_t *buf, uint64_t dev, uint64_t pipeline);
size_t enc_destroy_module(uint8_t *buf, uint64_t dev, uint64_t module);
size_t enc_destroy_layout(uint8_t *buf, uint64_t dev, uint64_t layout);
size_t enc_destroy_cache(uint8_t *buf, uint64_t dev, uint64_t cache);
