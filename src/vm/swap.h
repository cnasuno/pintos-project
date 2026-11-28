#ifndef VM_SWAP_H
#define VM_SWAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SWAP_SLOT_NONE SIZE_MAX

/* Once, after block roles and interrupts are ready.  False leaves swap
   disabled; ordinary VM execution can continue without swap. */
bool swap_init (void);
/* KPAGE must be a stable, page-aligned kernel buffer.  VM callers pin its
   frame throughout I/O.  Do not hold frame_lock or filesys_lock.
   Out returns an owned slot, or NONE without changing the source frame. */
size_t swap_out (const void *kpage);
/* Reads but retains SLOT.  Release it only after the mapping commits. */
void swap_in (size_t slot, void *kpage);
/* NONE is a no-op.  Only the slot's owner may read or release it. */
void swap_free (size_t slot);

#endif /* vm/swap.h */
