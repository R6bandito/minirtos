#include "minirtos.h"
#include "mr_internal.h"

/*
 * Target-specific 32-bit ABI size sanity checks on ARM Cortex-M:
 *   - mr_list_node_t : 8 bytes
 *   - mr_ready_queue_t : 4 + 32 * 8 = 260 bytes
 *   - mr_task_t : 92 bytes (zero implicit padding holes)
 */
#if defined(__ARM_EABI__) && (UINTPTR_MAX == 0xFFFFFFFFu)
MR_STATIC_ASSERT(sizeof(mr_list_node_t) == 8u, cm4_list_node_8_bytes);
MR_STATIC_ASSERT(sizeof(mr_waitq_t) == 8u, cm4_waitq_8_bytes);
MR_STATIC_ASSERT(sizeof(mr_ready_queue_t) == 260u, cm4_ready_queue_260_bytes);
MR_STATIC_ASSERT(offsetof(mr_task_t, exc_return) == 4u, cm4_tcb_exc_return_offset_4);
MR_STATIC_ASSERT(sizeof(mr_task_t) == 92u, cm4_tcb_exact_92_bytes);
MR_STATIC_ASSERT(sizeof(mr_sem_t) == 20u, cm4_sem_exact_20_bytes);
MR_STATIC_ASSERT(sizeof(mr_mutex_t) == 24u, cm4_mutex_exact_24_bytes);
MR_STATIC_ASSERT(sizeof(mr_mq_t) == 36u, cm4_mq_exact_36_bytes);
#endif

const char *mr_err_str(mr_err_t err)
{
    switch (err) {
    case MR_OK:              return "MR_OK";
    case MR_ERR_INVAL:       return "MR_ERR_INVAL";
    case MR_ERR_ALIGN:       return "MR_ERR_ALIGN";
    case MR_ERR_SIZE:        return "MR_ERR_SIZE";
    case MR_ERR_BUSY:        return "MR_ERR_BUSY";
    case MR_ERR_STATE:       return "MR_ERR_STATE";
    case MR_ERR_TIMEOUT:     return "MR_ERR_TIMEOUT";
    case MR_ERR_WOULD_BLOCK: return "MR_ERR_WOULD_BLOCK";
    case MR_ERR_FULL:        return "MR_ERR_FULL";
    case MR_ERR_EMPTY:       return "MR_ERR_EMPTY";
    case MR_ERR_DEADLOCK:    return "MR_ERR_DEADLOCK";
    case MR_ERR_NOT_OWNER:   return "MR_ERR_NOT_OWNER";
    case MR_ERR_ISR_CTX:     return "MR_ERR_ISR_CTX";
    default:                 return "MR_ERR_UNKNOWN";
    }
}
