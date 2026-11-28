#include "vm/page.h"
#include <stdint.h>
#include <string.h>
#include "filesys/file.h"
#include "threads/malloc.h"
#include "threads/synch.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#include "userprog/pagedir.h"
#include "userprog/process.h"
#include "vm/frame.h"

static bool valid_page (const void *);
static unsigned page_hash (const struct hash_elem *, void *aux);
static bool page_less (const struct hash_elem *, const struct hash_elem *,
                       void *aux);
static void page_destroy (struct hash_elem *, void *aux);

struct supplemental_page_table *
spt_create (void)
{
  struct supplemental_page_table *spt = malloc (sizeof *spt);

  if (spt == NULL)
    return NULL;
  if (!hash_init (&spt->pages, page_hash, page_less, NULL))
    {
      free (spt);
      return NULL;
    }
  spt->destroying = false;
  return spt;
}

struct supplemental_page *
spt_lookup (struct supplemental_page_table *spt, const void *uaddr)
{
  struct supplemental_page key;
  struct hash_elem *found;

  if (spt == NULL || uaddr == NULL || !is_user_vaddr (uaddr))
    return NULL;
  key.upage = pg_round_down (uaddr);
  if (!valid_page (key.upage))
    return NULL;
  found = hash_find (&spt->pages, &key.elem);
  return found != NULL ? hash_entry (found, struct supplemental_page, elem)
                       : NULL;
}

bool
spt_insert (struct supplemental_page_table *spt,
            struct supplemental_page *page)
{
  if (spt == NULL || page == NULL || !valid_page (page->upage))
    return false;
  ASSERT (page->frame == NULL);
  return hash_insert (&spt->pages, &page->elem) == NULL;
}

struct supplemental_page *
spt_remove (struct supplemental_page_table *spt, const void *upage)
{
  struct supplemental_page key;
  struct hash_elem *found;

  if (spt == NULL || !valid_page (upage))
    return NULL;
  key.upage = (void *) upage;
  found = hash_delete (&spt->pages, &key.elem);
  if (found != NULL)
    {
      struct supplemental_page *page;

      page = hash_entry (found, struct supplemental_page, elem);
      ASSERT (page->frame == NULL);
    }
  return found != NULL ? hash_entry (found, struct supplemental_page, elem)
                       : NULL;
}

void
spt_destroy (struct supplemental_page_table *spt)
{
  if (spt != NULL)
    {
      hash_destroy (&spt->pages, page_destroy);
      frame_finish_destroy (spt);
      free (spt);
    }
}

bool
vm_register_page (void *upage, bool writable, struct file *file,
                  off_t offset, size_t read_bytes)
{
  struct thread *owner = thread_current ();
  struct supplemental_page *page;

  if (!valid_page (upage) || owner->spt == NULL || owner->pagedir == NULL
      || read_bytes > PGSIZE || offset < 0
      || (read_bytes > 0 && file == NULL)
      || pagedir_get_page (owner->pagedir, upage) != NULL)
    return false;
  page = malloc (sizeof *page);
  if (page == NULL)
    return false;
  page->upage = upage;
  page->origin = read_bytes > 0 ? VM_PAGE_EXEC : VM_PAGE_ZERO;
  page->state = VM_PAGE_NONRESIDENT;
  page->writable = writable;
  page->private_copy = false;
  page->swap_slot = SWAP_SLOT_NONE;
  page->file = read_bytes > 0 ? file : NULL;
  page->offset = read_bytes > 0 ? offset : 0;
  page->read_bytes = read_bytes;
  page->frame = NULL;
  if (!spt_insert (owner->spt, page))
    {
      free (page);
      return false;
    }
  return true;
}

struct frame *
vm_claim_page (struct supplemental_page *page)
{
  struct thread *owner = thread_current ();
  struct frame *frame;
  bool from_swap;
  enum frame_claim_result result;

  ASSERT (!lock_held_by_current_thread (&filesys_lock));
  if (page == NULL || owner->spt == NULL || owner->pagedir == NULL
      || spt_lookup (owner->spt, page->upage) != page)
    return NULL;

  result = frame_begin_claim (page, &frame);
  if (result == FRAME_CLAIM_READY)
    return frame;
  if (result == FRAME_CLAIM_ERROR)
    return NULL;
  from_swap = page->swap_slot != SWAP_SLOT_NONE;
  /* A live private copy must never fall back to its original file/zero. */
  ASSERT (!page->private_copy || from_swap);
  frame = frame_alloc (page, !from_swap && page->origin == VM_PAGE_ZERO);
  if (frame == NULL)
    goto fail;
  if (from_swap)
    swap_in (page->swap_slot, frame->kpage);
  else if (page->origin == VM_PAGE_EXEC)
    {
      off_t bytes;

      lock_acquire (&filesys_lock);
      bytes = file_read_at (page->file, frame->kpage, page->read_bytes,
                            page->offset);
      lock_release (&filesys_lock);
      if (bytes != (off_t) page->read_bytes)
        goto fail;
      memset ((uint8_t *) frame->kpage + page->read_bytes, 0,
              PGSIZE - page->read_bytes);
    }
  if (pagedir_get_page (owner->pagedir, page->upage) != NULL
      || !pagedir_set_page (owner->pagedir, page->upage, frame->kpage,
                            page->writable))
    goto fail;
  frame_finish_claim (page, frame, true);
  return frame;                      /* Transfer the allocation pin. */

 fail:
  frame_finish_claim (page, frame, false);
  return NULL;
}

/* Eight MiB is our stack policy, not a course-mandated numeric limit. */
bool
vm_stack_access_valid (const void *uaddr, const void *user_esp)
{
  uintptr_t address = (uintptr_t) uaddr;
  uintptr_t esp = (uintptr_t) user_esp;
  uintptr_t top = (uintptr_t) PHYS_BASE;
  uintptr_t bottom = top - 8u * 1024 * 1024;

  if (address < bottom || address >= top || esp < bottom || esp > top)
    return false;
  /* PUSH/PUSHA may fault before adjusting ESP.  SUB followed by a store
     above ESP is also valid.  Conditional subtraction cannot underflow. */
  return address >= esp || esp - address <= 32;
}

struct frame *
vm_claim_user_page (const void *uaddr, bool writable, const void *user_esp)
{
  struct thread *owner = thread_current ();
  struct supplemental_page *page;
  struct frame *frame;
  bool created = false;

  ASSERT (!lock_held_by_current_thread (&filesys_lock));
  if (uaddr == NULL || !is_user_vaddr (uaddr)
      || owner->spt == NULL || owner->pagedir == NULL)
    return NULL;
  page = spt_lookup (owner->spt, uaddr);
  if (page == NULL)
    {
      void *upage;

      /* Validate the actual access before rounding to the page key. */
      if (!vm_stack_access_valid (uaddr, user_esp)
          || pagedir_get_page (owner->pagedir, uaddr) != NULL)
        return NULL;
      upage = pg_round_down (uaddr);
      if (!vm_register_page (upage, true, NULL, 0, 0))
        return NULL;
      page = spt_lookup (owner->spt, upage);
      ASSERT (page != NULL);
      created = true;
    }
  if (writable && !page->writable)
    return NULL;
  frame = vm_claim_page (page);
  if (frame == NULL && created)
    {
      /* Claim already returned partial frames/PTEs.  Existing metadata is
         never removed, including entries from earlier stack accesses. */
      ASSERT (page->state == VM_PAGE_NONRESIDENT && page->frame == NULL);
      struct supplemental_page *removed;

      ASSERT (page->swap_slot == SWAP_SLOT_NONE);
      removed = spt_remove (owner->spt, page->upage);
      ASSERT (removed == page);
      free (removed);
    }
  return frame;
}

static bool
valid_page (const void *upage)
{
  return (uintptr_t) upage >= PGSIZE && is_user_vaddr (upage)
         && pg_ofs (upage) == 0;
}

static unsigned
page_hash (const struct hash_elem *elem, void *aux UNUSED)
{
  const struct supplemental_page *page;

  page = hash_entry (elem, struct supplemental_page, elem);
  return hash_int ((int) pg_no (page->upage));
}

static bool
page_less (const struct hash_elem *a, const struct hash_elem *b,
           void *aux UNUSED)
{
  const struct supplemental_page *pa;
  const struct supplemental_page *pb;

  pa = hash_entry (a, struct supplemental_page, elem);
  pb = hash_entry (b, struct supplemental_page, elem);
  return (uintptr_t) pa->upage < (uintptr_t) pb->upage;
}

static void
page_destroy (struct hash_elem *elem, void *aux UNUSED)
{
  struct supplemental_page *page;

  page = hash_entry (elem, struct supplemental_page, elem);
  ASSERT (page->frame == NULL && page->state == VM_PAGE_NONRESIDENT);
  swap_free (page->swap_slot);
  page->swap_slot = SWAP_SLOT_NONE;
  free (page);
}
