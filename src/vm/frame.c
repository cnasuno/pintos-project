#include "vm/frame.h"
#include <debug.h>
#include <limits.h>
#include "threads/malloc.h"
#include "threads/palloc.h"
#include "threads/synch.h"
#include "threads/thread.h"
#include "userprog/pagedir.h"
#include "vm/page.h"

static struct list frame_list;
static struct lock frame_lock;

static void detach_frame (struct frame *);
static void destroy_frame (struct frame *);

void
frame_init (void)
{
  list_init (&frame_list);
  lock_init (&frame_lock);
}

struct frame *
frame_alloc (struct supplemental_page *page, bool zero)
{
  struct thread *owner = thread_current ();
  struct frame *frame;
  bool available;

  if (page == NULL || owner->pagedir == NULL || owner->spt == NULL
      || spt_lookup (owner->spt, page->upage) != page)
    return NULL;

  lock_acquire (&frame_lock);
  available = page->frame == NULL
              && pagedir_get_page (owner->pagedir, page->upage) == NULL;
  lock_release (&frame_lock);
  if (!available)
    return NULL;

  /* No allocator or I/O runs under the global table lock. */
  frame = malloc (sizeof *frame);
  if (frame == NULL)
    return NULL;
  frame->kpage = palloc_get_page (PAL_USER | (zero ? PAL_ZERO : 0));
  if (frame->kpage == NULL)
    {
      free (frame);
      return NULL;
    }
  frame->owner = owner;
  frame->page = page;
  frame->pin_count = 1;

  lock_acquire (&frame_lock);
  /* Stage B permits only the owner to change this page's connection. */
  ASSERT (page->frame == NULL);
  page->frame = frame;
  list_push_back (&frame_list, &frame->elem);
  lock_release (&frame_lock);
  return frame;
}

struct frame *
frame_pin (struct supplemental_page *page)
{
  struct frame *frame;

  if (page == NULL)
    return NULL;
  lock_acquire (&frame_lock);
  frame = page->frame;
  if (frame != NULL)
    {
      ASSERT (frame->owner == thread_current ());
      ASSERT (frame->page == page);
      ASSERT (frame->pin_count < UINT_MAX);
      frame->pin_count++;
    }
  lock_release (&frame_lock);
  return frame;
}

void
frame_unpin (struct frame *frame)
{
  ASSERT (frame != NULL);
  lock_acquire (&frame_lock);
  ASSERT (frame->owner == thread_current ());
  ASSERT (frame->page->frame == frame);
  ASSERT (frame->pin_count > 0);
  frame->pin_count--;
  lock_release (&frame_lock);
}

void
frame_free (struct frame *frame)
{
  if (frame == NULL)
    return;
  lock_acquire (&frame_lock);
  ASSERT (frame->owner == thread_current ());
  ASSERT (frame->pin_count == 1);
  frame->pin_count = 0;                /* Consume the caller's sole pin. */
  detach_frame (frame);
  lock_release (&frame_lock);
  destroy_frame (frame);
}

void
frame_release_all (struct thread *owner)
{
  struct list detached;
  struct list_elem *elem, *next;

  ASSERT (owner == thread_current ());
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
  list_remove (&frame->elem);
}

static void
destroy_frame (struct frame *frame)
{
  ASSERT (!lock_held_by_current_thread (&frame_lock));
  palloc_free_page (frame->kpage);
  free (frame);
}
