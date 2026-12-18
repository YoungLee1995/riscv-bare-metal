/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef RBM_NUMEN_BRIDGE_H
#define RBM_NUMEN_BRIDGE_H
#include "numen_queue.h"
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
/* The model is created, called, and destroyed exclusively by its worker. */
typedef int (*RbmNumenCancelled)(void *opaque);
typedef void *(*RbmNumenCreate)(const char *config, char *error, size_t error_size);
typedef int (*RbmNumenExecute)(void *model, const RbmNumenCommand *command,
    uint8_t *shared, size_t shared_size, RbmNumenCancelled cancelled,
    void *cancel_opaque, char *error, size_t error_size);
typedef int (*RbmNumenProgress)(void *model, char *error, size_t error_size);
typedef void (*RbmNumenDestroy)(void *model);
void *rbm_numen_create(const char *config, char *error, size_t error_size);
int rbm_numen_execute(void *model, const RbmNumenCommand *command,
    uint8_t *shared, size_t shared_size, RbmNumenCancelled cancelled,
    void *cancel_opaque, char *error, size_t error_size);
int rbm_numen_progress(void *model, char *error, size_t error_size);
void rbm_numen_destroy(void *model);
#ifdef __cplusplus
}
#endif
#endif
