#ifndef SKI_ENGINE_EMBED_H
#define SKI_ENGINE_EMBED_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Internal descriptor emitted by generated embedded binding objects and
 * consumed by the linked embedded engine runtime.  Not part of the public
 * C API; exported symbols stay hidden in final shared libraries. */
#define SKI_ENGINE_EMBEDDED_IMAGE_VERSION 1u
#define SKI_ENGINE_LEVEL_BYTECODE 0u
#define SKI_ENGINE_LEVEL_NATIVE 1u

typedef struct ski_engine_embedded_image {
    uint32_t version;
    uint32_t level;
    const uint8_t *data;
    size_t size;
    const char *default_entry;
    const char *source_name;
} ski_engine_embedded_image;

/* Register the single image linked into this runtime library.  Generated
 * binding objects call this from a static initializer. */
void ski_embed_register_image(const ski_engine_embedded_image *image);

#ifdef __cplusplus
}
#endif

#endif
