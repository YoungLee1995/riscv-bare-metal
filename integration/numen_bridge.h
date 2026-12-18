/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RBM_NUMEN_BRIDGE_H
#define RBM_NUMEN_BRIDGE_H

#include "numen_queue.h"
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

/* All calls, including memory/register accesses, execute on the model worker.
 * Offset is relative to the guest DDR or register aperture. */
typedef struct RbmNumenOptions {
    const char *config;
    const char *image;
    const char *inputs;
    const char *output;
    uint32_t scenario;
    uint32_t cores;
    uint32_t cluster_id;
} RbmNumenOptions;

typedef void *(*RbmNumenCreate)(const RbmNumenOptions *, char *, size_t);
typedef int (*RbmNumenAccess)(void *, int registers, int write, uint64_t offset,
                             uint8_t *, size_t, char *, size_t);
typedef int (*RbmNumenInject)(void *, uint32_t, const uint8_t *, size_t, char *, size_t);
typedef int (*RbmNumenProgress)(void *, char *, size_t);
typedef uint32_t (*RbmNumenIrqs)(void *);
typedef int (*RbmNumenDestroy)(void *, char *, size_t);

void *rbm_numen_create(const RbmNumenOptions *, char *, size_t);
int rbm_numen_access(void *, int, int, uint64_t, uint8_t *, size_t, char *, size_t);
int rbm_numen_inject(void *, uint32_t, const uint8_t *, size_t, char *, size_t);
int rbm_numen_progress(void *, char *, size_t);
uint32_t rbm_numen_irqs(void *);
int rbm_numen_destroy(void *, char *, size_t);
#ifdef __cplusplus
}
#endif
#endif
