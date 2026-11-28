#ifndef VM_FRAME_H
#define VM_FRAME_H

#include <stdbool.h>
#include <list.h>

struct supplemental_page;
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

void frame_init (void);
/* Allocates for the current owner's registered PAGE; returns one pin. */
struct frame *frame_alloc (struct supplemental_page *page, bool zero);
/* Only the owner may pin.  PAGE must remain alive throughout this call. */
struct frame *frame_pin (struct supplemental_page *page);
/* Releases one pin.  Do not use the released reference afterward. */
void frame_unpin (struct frame *);
/* Accepts NULL; otherwise consumes the owner's sole remaining pin. */
void frame_free (struct frame *);
/* OWNER must be current, with all its pins returned before this call. */
void frame_release_all (struct thread *owner);

#endif /* vm/frame.h */
