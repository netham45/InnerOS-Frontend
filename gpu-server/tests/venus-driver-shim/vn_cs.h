/* The command-stream interface the Venus driver's generated protocol headers (Mesa src/virtio/venus-protocol/vn_protocol_driver_*.h) expect, for the host test
 * tests/venus-context-lifecycle.c: a growable byte buffer as the encoder, handles that are their own ids.  Nothing here decodes: the renderer under test decodes. */
#ifndef VN_CS_SHIM_H
#define VN_CS_SHIM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct vn_cs_encoder {
    uint8_t *data;
    size_t len, cap;
};
struct vn_cs_decoder {
    const uint8_t *cur, *end;
    bool fatal;
};

static inline size_t vn_cs_encoder_get_len(const struct vn_cs_encoder *enc) { return enc->len; }
static inline bool vn_cs_encoder_reserve(struct vn_cs_encoder *enc, size_t size)
{
    if (enc->len + size <= enc->cap) return true;
    size_t cap = enc->cap ? enc->cap * 2 : 4096;
    while (cap < enc->len + size) cap *= 2;
    uint8_t *data = realloc(enc->data, cap);
    if (!data) abort();
    enc->data = data;
    enc->cap = cap;
    return true;
}
static inline void vn_cs_encoder_write(struct vn_cs_encoder *enc, size_t size, const void *val, size_t val_size)
{
    vn_cs_encoder_reserve(enc, size);
    memcpy(enc->data + enc->len, val, val_size);
    if (size > val_size) memset(enc->data + enc->len + val_size, 0, size - val_size);
    enc->len += size;
}

static inline void vn_cs_decoder_set_fatal(const struct vn_cs_decoder *dec) { ((struct vn_cs_decoder *)dec)->fatal = true; }
static inline void vn_cs_decoder_read(struct vn_cs_decoder *dec, size_t size, void *val, size_t val_size)
{
    if ((size_t)(dec->end - dec->cur) < size) { dec->fatal = true; return; }
    memcpy(val, dec->cur, val_size);
    dec->cur += size;
}
static inline void vn_cs_decoder_peek(const struct vn_cs_decoder *dec, size_t size, void *val, size_t val_size)
{
    if ((size_t)(dec->end - dec->cur) < size) return;
    memcpy(val, dec->cur, val_size);
}

/* a handle is its id */
static inline uint64_t vn_cs_handle_load_id(const void **handle, int type) { (void)type; return (uint64_t)(uintptr_t)*handle; }
static inline void vn_cs_handle_store_id(void **handle, uint64_t id, int type) { (void)type; *handle = (void *)(uintptr_t)id; }

/* the renderer under test is the one the guest would negotiate with: every extension and version the headers know */
static inline bool vn_cs_renderer_protocol_has_extension(uint32_t ext) { (void)ext; return true; }
static inline bool vn_cs_renderer_protocol_has_api_version(uint32_t version) { (void)version; return true; }

#endif
