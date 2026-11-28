#include "vm/frame.h"
#include <debug.h>
#include <limits.h>
#include <string.h>
#include "filesys/file.h"
#include "threads/interrupt.h"
#include "threads/malloc.h"
#include "threads/palloc.h"
#include "threads/synch.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#include "userprog/pagedir.h"
#include "userprog/process.h"
#include "vm/page.h"

static struct list frame_list;
static struct lock frame_lock;
static struct condition frame_changed;
static struct list_elem *clock_hand;
/* Detached frames and closing SPTs can still be returning resources. */
static size_t releasing_frames;
static size_t allocating_frames;
static size_t pending_destroys;
static unsigned resource_epoch;

struct recycle_status
  {
    bool retry;
    bool swap_full;
    unsigned epoch;
  };

struct scan_status
  {
    bool busy;
    bool pinned;
    bool self_pinned;
    bool needs_swap;
    bool needs_file;
  };

static void changed (void);
static struct frame *pin_locked (struct supplemental_page *);
static struct frame *select_victim (bool, bool, struct scan_status *);
static bool mmap_writeback (struct supplemental_page *, void *);
static struct frame *try_new_frame (struct supplemental_page *, bool, bool *);
static struct frame *recycle_frame (struct supplemental_page *,
                                    struct recycle_status *);
static void detach_frame (struct frame *);
static void destroy_frame (struct frame *);

void
frame_init (void)
{
  list_init (&frame_list);
  lock_init (&frame_lock);
  cond_init (&frame_changed);
  clock_hand = list_end (&frame_list);
}

/* Wakeups are hints: every waiter rechecks its predicate under the lock. */
static void
changed (void)
{
  ASSERT (lock_held_by_current_thread (&frame_lock));
  resource_epoch++;
  cond_broadcast (&frame_changed, &frame_lock);
}

enum frame_claim_result
frame_begin_claim (struct supplemental_page *page, struct frame **out)
{
  struct thread *owner = thread_current ();
  enum frame_claim_result result = FRAME_CLAIM_ERROR;

  *out = NULL;
  ASSERT (!lock_held_by_current_thread (&filesys_lock));
  lock_acquire (&frame_lock);
  while (!owner->spt->destroying && page->state == VM_PAGE_EVICTING)
    cond_wait (&frame_changed, &frame_lock);
  if (owner->spt->destroying
      || (page->mapping != NULL && page->mapping->closing))
    goto done;
  if (page->state == VM_PAGE_RESIDENT)
    {
      ASSERT (page->swap_slot == SWAP_SLOT_NONE);
      *out = pin_locked (page);
      ASSERT (*out != NULL);
      ASSERT (pagedir_get_page (owner->pagedir, page->upage) == (*out)->kpage);
      result = FRAME_CLAIM_READY;
    }
  else if (page->state == VM_PAGE_NONRESIDENT)
    {
      ASSERT (page->frame == NULL);
      if (pagedir_get_page (owner->pagedir, page->upage) == NULL)
        {
          page->state = VM_PAGE_LOADING;
          result = FRAME_CLAIM_LOAD;
        }
    }
  else
    {
      /* One execution thread per process: waiting on our own load would
         deadlock.  Kernel user copies must already have claimed pages. */
      ASSERT (page->state != VM_PAGE_LOADING);
    }
 done:
  lock_release (&frame_lock);
  return result;
}

/* Keep LOADING and its pin until slot return is complete.  In particular,
   an allocator must not mistake an in-flight slot return for swap-full. */
void
frame_finish_claim (struct supplemental_page *page, struct frame *frame,
                    bool success)
{
  size_t slot = SWAP_SLOT_NONE;

  lock_acquire (&frame_lock);
  ASSERT (page->state == VM_PAGE_LOADING);
  if (success)
    {
      enum intr_level old_level;
      uint32_t *pd = thread_current ()->pagedir;

      ASSERT (frame != NULL && page->frame == frame);
      ASSERT (frame->owner == thread_current () && frame->pin_count == 1);
      ASSERT (pagedir_get_page (pd, page->upage) == frame->kpage);
      /* File/zero/swap initialization used the kernel alias, not the user.
         Kernel PTEs are shared: flush the ACTIVE pd when clearing them. */
      old_level = intr_disable ();
      pagedir_set_accessed (pd, frame->kpage, false);
      pagedir_set_dirty (pd, frame->kpage, false);
      intr_set_level (old_level);
      slot = page->swap_slot;
      if (slot != SWAP_SLOT_NONE)
        page->private_copy = true;
      page->swap_slot = SWAP_SLOT_NONE; /* Local SLOT owns the pending return. */
    }
  else if (frame != NULL)
    {
      ASSERT (frame->owner == thread_current () && frame->pin_count == 1);
      frame->pin_count = 0;
      detach_frame (frame);
    }
  else
    page->state = VM_PAGE_NONRESIDENT;
  lock_release (&frame_lock);

  /* Never acquire the swap or allocator lock under frame_lock. */
  if (success)
    swap_free (slot);
  else if (frame != NULL)
    destroy_frame (frame);

  lock_acquire (&frame_lock);
  if (success)
    {
      ASSERT (page->state == VM_PAGE_LOADING && page->frame == frame);
      page->state = VM_PAGE_RESIDENT;
    }
  changed ();
  lock_release (&frame_lock);
}

/* Account for user pages between palloc and publication in the table.
   Without this marker, a preempted allocation could look like lost memory
   (or swap-full) to another allocator.  Failed PAL attempts are not progress. */
static struct frame *
try_new_frame (struct supplemental_page *page, bool zero, bool *pool_empty)
{
  struct frame *frame = NULL;
  void *kpage;

  lock_acquire (&frame_lock);
  allocating_frames++;
  lock_release (&frame_lock);
  kpage = palloc_get_page (PAL_USER | (zero ? PAL_ZERO : 0));
  *pool_empty = kpage == NULL;
  if (kpage != NULL)
    {
      frame = malloc (sizeof *frame);
      if (frame == NULL)
        palloc_free_page (kpage);
      else
        {
          frame->kpage = kpage;
          frame->owner = thread_current ();
          frame->page = page;
          frame->pin_count = 1;
        }
    }
  lock_acquire (&frame_lock);
  ASSERT (allocating_frames > 0);
  allocating_frames--;
  if (frame != NULL)
    {
      ASSERT (!thread_current ()->spt->destroying && page->frame == NULL);
      page->frame = frame;
      list_push_back (&frame_list, &frame->elem);
    }
  if (kpage != NULL)
    changed ();
  else
    cond_broadcast (&frame_changed, &frame_lock);
  lock_release (&frame_lock);
  return frame;
}

struct frame *
frame_alloc (struct supplemental_page *page, bool zero)
{
  struct thread *owner = thread_current ();
  struct frame *frame;
  bool pool_empty;

  ASSERT (!lock_held_by_current_thread (&filesys_lock));
  if (page == NULL || owner->pagedir == NULL || owner->spt == NULL
      || spt_lookup (owner->spt, page->upage) != page)
    return NULL;
  ASSERT (page->state == VM_PAGE_LOADING && page->frame == NULL);
  for (;;)
    {
      struct recycle_status status;

      frame = try_new_frame (page, zero, &pool_empty);
      if (frame != NULL || !pool_empty)
        return frame;               /* Descriptor OOM is not pool exhaustion. */
      frame = recycle_frame (page, &status);
      if (frame != NULL)
        {
          if (zero)
            memset (frame->kpage, 0, PGSIZE);
          return frame;
        }
      if (status.retry)
        continue;
      /* Exit could have returned a physical page between our first PAL
         failure and taking frame_lock.  Check the pool before failing. */
      frame = try_new_frame (page, zero, &pool_empty);
      if (frame != NULL || !pool_empty)
        return frame;
      if (status.swap_full)
        {
          bool unchanged;
          enum intr_level old_level;

          lock_acquire (&frame_lock);
          old_level = intr_disable ();
          unchanged = status.epoch == resource_epoch && allocating_frames == 0
                      && releasing_frames == 0 && pending_destroys == 0;
          lock_release (&frame_lock);
          if (unchanged)
            PANIC ("Swap full: no reconstructible eviction victim");
          intr_set_level (old_level);
          continue;
        }
      return NULL;
    }
}

/* frame_lock is held.  A bounded scan with interrupts off prevents a
   preempted owner from setting A again between our two clock revolutions.
   No allocation, blocking, or I/O is performed in this section. */
static struct frame *
select_victim (bool no_swap, bool no_file, struct scan_status *status)
{
  size_t budget = list_size (&frame_list) * 2;
  uint32_t *active = thread_current ()->pagedir;
  enum intr_level old_level = intr_disable ();
  struct frame *victim = NULL;

  ASSERT (lock_held_by_current_thread (&frame_lock));
  memset (status, 0, sizeof *status);
  while (budget-- > 0)
    {
      struct frame *frame;
      struct supplemental_page *page;
      uint32_t *pd;
      bool dirty;

      if (clock_hand == list_end (&frame_list))
        clock_hand = list_begin (&frame_list);
      frame = list_entry (clock_hand, struct frame, elem);
      clock_hand = list_next (clock_hand);
      page = frame->page;
      pd = frame->owner->pagedir;
      ASSERT (page->frame == frame);
      if (page->state == VM_PAGE_EVICTING)
        {
          status->busy = true;
          continue;
        }
      if (frame->pin_count != 0)
        {
          status->pinned = true;
          if (frame->owner == thread_current ())
            status->self_pinned = true;
        }
      if (page->state == VM_PAGE_LOADING || frame->owner->spt->destroying
          || (page->mapping != NULL && page->mapping->closing))
        {
          status->busy = true;
          continue;
        }
      if (frame->pin_count != 0)
        continue;
      ASSERT (page->state == VM_PAGE_RESIDENT);
      /* An unrelated mapping must never be removed. */
      if (pd == NULL || pagedir_get_page (pd, page->upage) != frame->kpage)
        continue;
      if (pagedir_is_accessed (pd, page->upage)
          || pagedir_is_accessed (active, frame->kpage))
        {
          pagedir_set_accessed (pd, page->upage, false);
          pagedir_set_accessed (active, frame->kpage, false);
          continue;
        }
      dirty = pagedir_is_dirty (pd, page->upage)
              || pagedir_is_dirty (active, frame->kpage);
      if (no_file && page->origin == VM_PAGE_MMAP && dirty)
        {
          status->needs_file = true;
          continue;
        }
      if (no_swap && page->origin != VM_PAGE_MMAP
          && (dirty || page->private_copy))
        {
          status->needs_swap = true;
          continue;
        }
      victim = frame;
      break;
    }
  intr_set_level (old_level);
  return victim;
}

/* Return an existing descriptor and physical page directly to PAGE.  No
   physical-page free/reallocate window is exposed to competing allocators. */
static struct frame *
recycle_frame (struct supplemental_page *page, struct recycle_status *result)
{
  bool swap_full = false;
  unsigned full_epoch = 0;
  size_t file_budget;

  memset (result, 0, sizeof *result);
  lock_acquire (&frame_lock);
  file_budget = list_size (&frame_list);
  for (;;)
    {
      struct scan_status status;
      struct supplemental_page *old_page;
      struct frame *frame;
      uint32_t *pd, *active;
      size_t slot;
      unsigned reserved_epoch;
      bool user_a, user_d, kernel_a, kernel_d, save, mapped, stored;
      enum intr_level old_level;

      if (swap_full && full_epoch != resource_epoch)
        {
          result->retry = true;
          lock_release (&frame_lock);
          return NULL;
        }
      frame = select_victim (swap_full, file_budget == 0, &status);
      if (frame == NULL)
        {
          /* Busy I/O and teardown have independent producers.  Plain pins
             may depend on this caller: never wait while holding our own. */
          if (status.busy || allocating_frames != 0
              || releasing_frames != 0 || pending_destroys != 0
              || (status.pinned && !status.self_pinned))
            {
              cond_wait (&frame_changed, &frame_lock);
              result->retry = true; /* Retry PAL_USER too: exit may free it. */
              lock_release (&frame_lock);
              return NULL;
            }
          result->swap_full = swap_full && status.needs_swap
                              && !status.pinned && !status.needs_file;
          result->epoch = resource_epoch;
          lock_release (&frame_lock);
          return NULL;             /* Empty table or self-pinned exhaustion. */
        }
      old_page = frame->page;
      pd = frame->owner->pagedir;
      active = thread_current ()->pagedir;
      /* The selected owner can run without frame_lock.  Take the final
         bit snapshot and revoke its mapping atomically on this one CPU. */
      old_level = intr_disable ();
      ASSERT (pagedir_get_page (pd, old_page->upage) == frame->kpage);
      user_a = pagedir_is_accessed (pd, old_page->upage);
      user_d = pagedir_is_dirty (pd, old_page->upage);
      kernel_a = pagedir_is_accessed (active, frame->kpage);
      kernel_d = pagedir_is_dirty (active, frame->kpage);
      mapped = old_page->origin == VM_PAGE_MMAP;
      save = old_page->private_copy || user_d || kernel_d;
      /* A timer may have run the owner after select_victim returned. */
      if ((swap_full && save && !mapped)
          || (mapped && save && file_budget == 0) || user_a || kernel_a)
        {
          pagedir_set_accessed (pd, old_page->upage, false);
          pagedir_set_accessed (active, frame->kpage, false);
          intr_set_level (old_level);
          continue;
        }
      ASSERT (old_page->swap_slot == SWAP_SLOT_NONE && frame->pin_count == 0);
      old_page->state = VM_PAGE_EVICTING;
      frame->pin_count = 1;          /* Internal reservation, not an owner pin. */
      pagedir_clear_page (pd, old_page->upage);
      intr_set_level (old_level);
      reserved_epoch = resource_epoch;
      lock_release (&frame_lock);

      slot = !mapped && save ? swap_out (frame->kpage) : SWAP_SLOT_NONE;
      stored = mapped ? (!save || mmap_writeback (old_page, frame->kpage))
                      : (!save || slot != SWAP_SLOT_NONE);

      lock_acquire (&frame_lock);
      ASSERT (old_page->state == VM_PAGE_EVICTING && old_page->frame == frame);
      ASSERT (frame->pin_count == 1);
      if (!stored)
        {
          bool restored;

          /* Teardown waits for this reservation; the original page table
             still exists, so restoring this PTE cannot allocate memory. */
          old_level = intr_disable ();
          ASSERT (pagedir_get_page (pd, old_page->upage) == NULL);
          restored = pagedir_set_page (pd, old_page->upage, frame->kpage,
                                        old_page->writable);
          ASSERT (restored);
          pagedir_set_accessed (pd, old_page->upage, user_a);
          pagedir_set_dirty (pd, old_page->upage, user_d);
          pagedir_set_accessed (active, frame->kpage, kernel_a);
          pagedir_set_dirty (active, frame->kpage, kernel_d);
          old_page->state = VM_PAGE_RESIDENT;
          frame->pin_count = 0;
          intr_set_level (old_level);
          /* Do not count our own rollback as new capacity. */
          cond_broadcast (&frame_changed, &frame_lock);
          if (reserved_epoch != resource_epoch)
            {
              result->retry = true;
              lock_release (&frame_lock);
              return NULL;
            }
          if (mapped)
            {
              ASSERT (file_budget > 0);
              file_budget--;        /* Bounded retries, then other backings. */
            }
          else
            {
              swap_full = true;
              full_epoch = resource_epoch;
            }
          continue;                /* Search clean victims before panic. */
        }
      old_page->swap_slot = slot;
      if (save && !mapped)
        old_page->private_copy = true;
      old_page->frame = NULL;
      old_page->state = VM_PAGE_NONRESIDENT;
      frame->owner = thread_current ();
      frame->page = page;
      ASSERT (page->state == VM_PAGE_LOADING && page->frame == NULL);
      page->frame = frame;
      changed ();
      lock_release (&frame_lock);
      /* Never dereference the old page/owner after releasing the lock:
         a waiting exit may now destroy both. */
      return frame;
    }
}

static struct frame *
pin_locked (struct supplemental_page *page)
{
  struct frame *frame = page->frame;

  ASSERT (lock_held_by_current_thread (&frame_lock));
  if (page->state != VM_PAGE_RESIDENT)
    return NULL;
  ASSERT (frame != NULL && frame->owner == thread_current ());
  ASSERT (frame->page == page && frame->pin_count < UINT_MAX);
  frame->pin_count++;
  return frame;
}

struct frame *
frame_pin (struct supplemental_page *page)
{
  struct frame *frame;

  if (page == NULL)
    return NULL;
  lock_acquire (&frame_lock);
  frame = pin_locked (page);
  lock_release (&frame_lock);
  return frame;
}

void
frame_unpin (struct frame *frame)
{
  ASSERT (frame != NULL);
  lock_acquire (&frame_lock);
  ASSERT (frame->owner == thread_current ());
  ASSERT (frame->page->frame == frame && frame->page->state == VM_PAGE_RESIDENT);
  ASSERT (frame->pin_count > 0);
  frame->pin_count--;
  changed ();
  lock_release (&frame_lock);
}

void
frame_free (struct frame *frame)
{
  if (frame == NULL)
    return;
  lock_acquire (&frame_lock);
  ASSERT (frame->owner == thread_current ());
  ASSERT (frame->page->state != VM_PAGE_EVICTING);
  ASSERT (frame->pin_count == 1);
  frame->pin_count = 0;
  detach_frame (frame);
  lock_release (&frame_lock);
  destroy_frame (frame);
}

void
frame_begin_destroy (struct thread *owner)
{
  struct list_elem *elem;
  bool busy;

  ASSERT (owner == thread_current ());
  ASSERT (!lock_held_by_current_thread (&filesys_lock));
  lock_acquire (&frame_lock);
  if (owner->spt != NULL && !owner->spt->destroying)
    {
      owner->spt->destroying = true;
      pending_destroys++;
    }
  do
    {
      busy = false;
      for (elem = list_begin (&frame_list); elem != list_end (&frame_list);
           elem = list_next (elem))
        {
          struct frame *frame = list_entry (elem, struct frame, elem);

          if (frame->owner == owner && frame->page->state == VM_PAGE_EVICTING)
            busy = true;
        }
      if (busy)
        cond_wait (&frame_changed, &frame_lock);
    }
  while (busy);
  lock_release (&frame_lock);
}

void
frame_release_all (struct thread *owner)
{
  struct list detached;
  struct list_elem *elem, *next;

  frame_begin_destroy (owner);
  ASSERT (owner->spt == NULL || list_empty (&owner->spt->mappings));
  list_init (&detached);
  lock_acquire (&frame_lock);
  for (elem = list_begin (&frame_list); elem != list_end (&frame_list);
       elem = next)
    {
      struct frame *frame = list_entry (elem, struct frame, elem);

      next = list_next (elem);
      if (frame->owner == owner)
        {
          ASSERT (frame->pin_count == 0);
          ASSERT (frame->page->state == VM_PAGE_RESIDENT);
          detach_frame (frame);
          list_push_back (&detached, &frame->elem);
        }
    }
  lock_release (&frame_lock);
  while (!list_empty (&detached))
    {
      struct frame *frame;

      frame = list_entry (list_pop_front (&detached), struct frame, elem);
      destroy_frame (frame);
    }
}

/* MAPPING stays alive until every entry and its reservation is gone.
   Only its owner changes the hash/list; the shared closing gate and frame
   states are protected here, without nesting the filesystem lock. */
void
frame_begin_unmap (struct vm_mapping *mapping)
{
  struct list_elem *elem;
  bool busy;

  ASSERT (!lock_held_by_current_thread (&filesys_lock));
  lock_acquire (&frame_lock);
  ASSERT (!mapping->closing);
  mapping->closing = true;
  do
    {
      busy = false;
      for (elem = list_begin (&frame_list); elem != list_end (&frame_list);
           elem = list_next (elem))
        {
          struct frame *frame = list_entry (elem, struct frame, elem);

          if (frame->page->mapping == mapping)
            {
              ASSERT (frame->owner == thread_current ());
              if (frame->page->state == VM_PAGE_EVICTING)
                busy = true;
              else
                ASSERT (frame->page->state == VM_PAGE_RESIDENT
                        && frame->pin_count == 0);
            }
        }
      if (busy)
        cond_wait (&frame_changed, &frame_lock);
    }
  while (busy);
  lock_release (&frame_lock);
}

void
frame_cancel_unmap (struct vm_mapping *mapping)
{
  lock_acquire (&frame_lock);
  ASSERT (mapping->closing);
  mapping->closing = false;
  changed ();
  lock_release (&frame_lock);
}

static bool
mmap_writeback (struct supplemental_page *page, void *kpage)
{
  off_t bytes;

  ASSERT (!lock_held_by_current_thread (&frame_lock));
  ASSERT (!lock_held_by_current_thread (&filesys_lock));
  ASSERT (page->origin == VM_PAGE_MMAP && page->mapping != NULL);
  ASSERT (page->swap_slot == SWAP_SLOT_NONE && !page->private_copy);
  lock_acquire (&filesys_lock);
  bytes = file_write_at (page->file, kpage, page->read_bytes, page->offset);
  lock_release (&filesys_lock);
  return bytes == (off_t) page->read_bytes;
}

/* Flush without allocating a frame or releasing any entry.  A two-pass
   unmap can therefore recover a complete mapping after a short write. */
bool
frame_flush_mmap_page (struct supplemental_page *page)
{
  struct frame *frame;
  uint32_t *pd = thread_current ()->pagedir;
  bool user_a, user_d, kernel_a, kernel_d, success, restored;
  enum intr_level old_level;

  ASSERT (!lock_held_by_current_thread (&filesys_lock));
  lock_acquire (&frame_lock);
  ASSERT (page->origin == VM_PAGE_MMAP && page->mapping->closing);
  ASSERT (page->swap_slot == SWAP_SLOT_NONE && !page->private_copy);
  if (page->state == VM_PAGE_NONRESIDENT)
    {
      ASSERT (page->frame == NULL);
      lock_release (&frame_lock);
      return true;
    }
  frame = page->frame;
  ASSERT (page->state == VM_PAGE_RESIDENT && frame != NULL);
  ASSERT (frame->owner == thread_current () && frame->pin_count == 0);
  ASSERT (pagedir_get_page (pd, page->upage) == frame->kpage);
  old_level = intr_disable ();
  user_a = pagedir_is_accessed (pd, page->upage);
  user_d = pagedir_is_dirty (pd, page->upage);
  kernel_a = pagedir_is_accessed (pd, frame->kpage);
  kernel_d = pagedir_is_dirty (pd, frame->kpage);
  if (!user_d && !kernel_d)
    {
      intr_set_level (old_level);
      lock_release (&frame_lock);
      return true;
    }
  page->state = VM_PAGE_EVICTING;
  frame->pin_count = 1;
  pagedir_clear_page (pd, page->upage);
  intr_set_level (old_level);
  lock_release (&frame_lock);

  success = mmap_writeback (page, frame->kpage);

  lock_acquire (&frame_lock);
  ASSERT (page->state == VM_PAGE_EVICTING && page->frame == frame);
  ASSERT (frame->pin_count == 1);
  old_level = intr_disable ();
  ASSERT (pagedir_get_page (pd, page->upage) == NULL);
  restored = pagedir_set_page (pd, page->upage, frame->kpage, page->writable);
  ASSERT (restored);                /* Original page table still exists. */
  pagedir_set_accessed (pd, page->upage, user_a);
  pagedir_set_dirty (pd, page->upage, success ? false : user_d);
  pagedir_set_accessed (pd, frame->kpage, kernel_a);
  pagedir_set_dirty (pd, frame->kpage, success ? false : kernel_d);
  page->state = VM_PAGE_RESIDENT;
  frame->pin_count = 0;
  intr_set_level (old_level);
  if (success)
    changed ();
  else
    cond_broadcast (&frame_changed, &frame_lock);
  lock_release (&frame_lock);
  return success;
}

/* Called after hash destruction has returned every slot, before freeing
   the SPT.  Closing processes without resident frames still count. */
void
frame_finish_destroy (struct supplemental_page_table *spt)
{
  lock_acquire (&frame_lock);
  if (spt->destroying)
    {
      ASSERT (pending_destroys > 0);
      pending_destroys--;
      changed ();
    }
  lock_release (&frame_lock);
}

/* Remove only this frame's mapping, leaving an unrelated PTE untouched. */
static void
detach_frame (struct frame *frame)
{
  uint32_t *pd = frame->owner->pagedir;

  ASSERT (lock_held_by_current_thread (&frame_lock));
  ASSERT (frame->page->frame == frame);
  if (pd != NULL
      && pagedir_get_page (pd, frame->page->upage) == frame->kpage)
    pagedir_clear_page (pd, frame->page->upage);
  frame->page->frame = NULL;
  frame->page->state = VM_PAGE_NONRESIDENT;
  if (clock_hand == &frame->elem)
    clock_hand = list_next (clock_hand);
  list_remove (&frame->elem);
  releasing_frames++;
}

static void
destroy_frame (struct frame *frame)
{
  ASSERT (!lock_held_by_current_thread (&frame_lock));
  palloc_free_page (frame->kpage);
  free (frame);
  lock_acquire (&frame_lock);
  ASSERT (releasing_frames > 0);
  releasing_frames--;
  changed ();
  lock_release (&frame_lock);
}
