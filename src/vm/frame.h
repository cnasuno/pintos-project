#ifndef VM_FRAME_H
#define VM_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <list.h>

struct supplemental_page;
struct supplemental_page_table;
struct thread;

/* The frame module owns KPAGE and this descriptor.  OWNER and PAGE are
   borrowed and must outlive the descriptor. */
struct frame
  {
    void *kpage;
    struct thread *owner;
    struct supplemental_page *page;
    unsigned pin_count;                /* Protected by frame_lock. */
    struct list_elem elem;
  };

enum frame_claim_result
  {
    FRAME_CLAIM_ERROR,
    FRAME_CLAIM_READY,
    FRAME_CLAIM_LOAD
  };

void frame_init (void);
/* Atomically pin a resident page, or reserve it for loading.  Waits for
   remote eviction; owner must keep PAGE alive and hold no filesys_lock. */
enum frame_claim_result frame_begin_claim (struct supplemental_page *,
                                          struct frame **);
/* Complete a reserved load.  Success retains one pin and frees the old
   swap slot; failure consumes any partial frame and retains the slot. */
void frame_finish_claim (struct supplemental_page *, struct frame *, bool);
/* Finish the teardown barrier after SPT slots have been returned. */
void frame_finish_destroy (struct supplemental_page_table *);
/* Allocate/recycle for a LOADING page; returns its initial pin. */
struct frame *frame_alloc (struct supplemental_page *page, bool zero);
/* Try to pin a RESIDENT page atomically; NULL if busy/nonresident. */
struct frame *frame_pin (struct supplemental_page *page);
/* Releases one pin.  Do not use the released reference afterward. */
void frame_unpin (struct frame *);
/* Accepts NULL; otherwise consumes the owner's sole remaining pin. */
void frame_free (struct frame *);
/* OWNER must be current, with all its pins returned before this call. */
void frame_release_all (struct thread *owner);

#endif /* vm/frame.h */
