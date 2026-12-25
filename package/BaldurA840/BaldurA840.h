// SPDX-License-Identifier: BSD-2-Clause-Patent
// BALDUR (TB323FU / SM8850P) Adreno 840v2 hardware GPU driver contract & cross-TU declarations.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
#include <IOKit/IOTypes.h>
class IOService;
class IOUserClient;
class OSDictionary;
class OSMetaClass;
extern "C" {
#endif

/* Shared BO table & UserClient token capacity (must stay identical across Core + Uc). */
#define BALDUR_GPU_MAX_BOS 16384u

/* Public C contract (M4-CONTRACT.md section 2.2) */
void native_baldur_a840_start(void);
int baldur_a840_ready(void);
int baldur_a840_accel_ready(void);
uint32_t baldur_a840_chip_id(void);
uint32_t baldur_a840_issued(void);
uint32_t baldur_a840_retired(void);
uint32_t baldur_a840_prop_reads(void);
bool baldur_a840_owned_coherent(void);

/* Fence synchronization hooks for BaldurGopDisplay (M4-CONTRACT.md section 2.3) */
bool native_adreno_fences(uint32_t *submitted, uint32_t *retired);
bool native_adreno_fences_detail(uint32_t *submitted, uint32_t *retired, uint32_t *ring_retired);

/* Core bring-up & runtime engine entry points (BaldurA840Core.c) */
void baldur_a840_pool_reserve(void);
int baldur_a840_bringup_sync(int target_level);
uint32_t baldur_a840_input_bits(void);
int baldur_a840_irq(void);
void baldur_a840_irq_attach(void (*enable)(void));

int baldur_a840_open(void);
void baldur_a840_close(int client);
void baldur_a840_window(int client, uint64_t *start, uint64_t *size);
int baldur_a840_bo_alloc(int client, uint64_t bytes, uint32_t align_log2, uint64_t *handle);
int baldur_a840_bo_map(int client, uint64_t handle, uint64_t iova, uint32_t perm);
int baldur_a840_bo_free(int client, uint64_t handle);
int baldur_a840_bo_lease(int client, uint64_t handle, int delta, uint32_t *token, uint64_t *bytes, uint32_t *leases);
int baldur_a840_token_phys(int client, uint32_t token, uint64_t *pa, uint64_t *bytes);
int baldur_a840_bo_meta(int client, uint64_t handle, bool set, char *text, uint32_t *len);
int baldur_a840_submit(int client, const uint64_t *iova, const uint64_t *bytes, unsigned n, uint64_t *fence);
void baldur_a840_check_handles(int client, const uint64_t *handle, const uint64_t *iova, const uint64_t *bytes, unsigned n);
int baldur_a840_wait(uint64_t fence, uint64_t timeout_ns);
uint64_t baldur_a840_timestamp(void);
int baldur_a840_bo_import(int client, const uint64_t *pages, uint32_t n, void *ref, bool readonly, uint64_t *handle);

/* Helpers implemented in BaldurA840Uc.cpp for BaldurA840Core.c */
void baldur_a840_release_ref(void *ref);
void baldur_a840_io_free_data(void *ptr, uint32_t len);
uint64_t baldur_a840_alloc_contig(uint64_t bytes, uint64_t *pa);

#ifdef __cplusplus
/* IOKit UserClient / AGXAccelerator hooks across BaldurA840Uc.cpp, BaldurA840Accel.cpp, BaldurA840Start.cpp */
IOService *baldur_a840_published_service(void);
IOReturn baldur_a840_new_client(IOService *owner, task_t owningTask, void *securityID,
                                UInt32 type, OSDictionary *properties, IOUserClient **handler);
void baldur_a840_uc_publish(void);

const OSMetaClass *native_baldur_a840_accel_parent(void);
IOService *baldur_a840_accel_allocate(void);
uint32_t baldur_a840_accel_instance_size(void);
}
#endif
