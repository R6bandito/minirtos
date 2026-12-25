#ifndef MR_ERR_H
#define MR_ERR_H

/*
 * Unified error codes returned by all minirtos public APIs.
 */
typedef enum {
    MR_OK = 0,              /* Operation succeeded */
    MR_ERR_INVAL,           /* NULL pointer or out-of-range argument */
    MR_ERR_ALIGN,           /* Provided buffer violates alignment requirement */
    MR_ERR_SIZE,            /* Provided buffer or capacity is smaller than minimum */
    MR_ERR_BUSY,            /* Object is active/in-use (e.g. re-init live task, delete lock owner) */
    MR_ERR_STATE,           /* Invalid object or kernel lifecycle state */
    MR_ERR_TIMEOUT,         /* Blocking wait expired before resource became ready */
    MR_ERR_WOULD_BLOCK,     /* Non-blocking call (MR_NO_WAIT / ISR) cannot complete immediately */
    MR_ERR_FULL,            /* Queue or semaphore count has reached maximum capacity */
    MR_ERR_EMPTY,           /* Queue or semaphore has no items available */
    MR_ERR_DEADLOCK,        /* Mutex owner attempted recursive re-lock */
    MR_ERR_NOT_OWNER,       /* Caller attempting unlock does not own the mutex */
    MR_ERR_ISR_CTX          /* API called from forbidden context (thread vs ISR mismatch) */
} mr_err_t;

/* Convert an mr_err_t code into a constant ASCII diagnostic string. */
const char *mr_err_str(mr_err_t err);

#endif /* MR_ERR_H */
