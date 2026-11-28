#include "vm/page.h"
#include <stdint.h>
#include <limits.h>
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
static bool unmap_mapping (struct vm_mapping *, bool exiting);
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
  list_init (&spt->mappings);
  spt->next_mapid = 1;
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
      ASSERT (list_empty (&spt->mappings));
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
  page->mapping = NULL;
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
  ASSERT (page->origin != VM_PAGE_MMAP
          || (!from_swap && !page->private_copy && page->mapping != NULL));
  /* A live private copy must never fall back to its original file/zero. */
  ASSERT (!page->private_copy || from_swap);
  frame = frame_alloc (page, !from_swap && page->origin == VM_PAGE_ZERO);
  if (frame == NULL)
    goto fail;
  if (from_swap)
    swap_in (page->swap_slot, frame->kpage);
  else if (page->origin == VM_PAGE_EXEC || page->origin == VM_PAGE_MMAP)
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

/* Publish only after every page is registered.  No user frames exist yet,
   so owner-only hash operations cannot race with a remote eviction. */
int
vm_mmap (struct file *source, void *addr)
{
  struct thread *owner = thread_current ();
  struct supplemental_page_table *spt = owner->spt;
  struct vm_mapping *mapping;
  uintptr_t base = (uintptr_t) addr;
  size_t pages, i, registered = 0;

  ASSERT (!lock_held_by_current_thread (&filesys_lock));
  if (source == NULL || spt == NULL || owner->pagedir == NULL
      || spt->destroying || !valid_page (addr) || spt->next_mapid == INT_MAX)
    return -1;
  mapping = malloc (sizeof *mapping);
  if (mapping == NULL)
    return -1;
  lock_acquire (&filesys_lock);
  mapping->file = file_reopen (source);
  mapping->length = mapping->file != NULL ? file_length (mapping->file) : 0;
  lock_release (&filesys_lock);
  if (mapping->file == NULL || mapping->length <= 0)
    goto fail;
  pages = (size_t) mapping->length / PGSIZE
          + (mapping->length % PGSIZE != 0);
  /* Division first: neither round-up nor base + length can overflow. */
  if (pages > ((uintptr_t) PHYS_BASE - base) / PGSIZE)
    goto fail;
  for (i = 0; i < pages; i++)
    {
      void *upage = (void *) (base + i * PGSIZE);

      if (spt_lookup (spt, upage) != NULL
          || pagedir_get_page (owner->pagedir, upage) != NULL)
        goto fail;
    }
  mapping->id = spt->next_mapid;
  mapping->base = addr;
  mapping->closing = false;
  for (i = 0; i < pages; i++)
    {
      void *upage = (void *) (base + i * PGSIZE);
      size_t remaining = (size_t) mapping->length - i * PGSIZE;
      size_t bytes = remaining < PGSIZE ? remaining : PGSIZE;
      struct supplemental_page *page;

      if (!vm_register_page (upage, true, mapping->file,
                             (off_t) (i * PGSIZE), bytes))
        goto fail;
      page = spt_lookup (spt, upage);
      page->origin = VM_PAGE_MMAP;
      page->mapping = mapping;
      registered++;
    }
  list_push_back (&spt->mappings, &mapping->elem);
  spt->next_mapid++;                 /* Guarded above; failed calls use no ID. */
  return mapping->id;

 fail:
  while (registered > 0)
    {
      struct supplemental_page *page;

      registered--;
      page = spt_remove (spt, (void *) (base + registered * PGSIZE));
      ASSERT (page != NULL && page->mapping == mapping);
      ASSERT (page->frame == NULL && page->swap_slot == SWAP_SLOT_NONE);
      free (page);
    }
  lock_acquire (&filesys_lock);
  file_close (mapping->file);
  lock_release (&filesys_lock);
  free (mapping);
  return -1;
}

bool
vm_munmap (int mapid)
{
  struct supplemental_page_table *spt = thread_current ()->spt;
  struct list_elem *elem;

  ASSERT (!lock_held_by_current_thread (&filesys_lock));
  if (spt == NULL)
    return true;
  for (elem = list_begin (&spt->mappings); elem != list_end (&spt->mappings);
       elem = list_next (elem))
    {
      struct vm_mapping *mapping = list_entry (elem, struct vm_mapping, elem);

      if (mapping->id == mapid)
        return unmap_mapping (mapping, false);
    }
  return true;                      /* Invalid/already unmapped ID: no-op. */
}

bool
vm_unmap_all (void)
{
  struct supplemental_page_table *spt = thread_current ()->spt;
  bool success = true;

  ASSERT (!lock_held_by_current_thread (&filesys_lock));
  if (spt == NULL)
    return true;
  ASSERT (spt->destroying);
  while (!list_empty (&spt->mappings))
    {
      struct vm_mapping *mapping;

      mapping = list_entry (list_front (&spt->mappings), struct vm_mapping, elem);
      if (!unmap_mapping (mapping, true))
        success = false;
    }
  return success;
}

/* Two passes keep the entire mapping intact on an explicit-unmap error.
   Successful earlier writes are not a transaction on the file system.
   Exit cannot retain an address space forever on a permanent I/O error. */
static bool
unmap_mapping (struct vm_mapping *mapping, bool exiting)
{
  struct supplemental_page_table *spt = thread_current ()->spt;
  size_t pages = (size_t) mapping->length / PGSIZE
                 + (mapping->length % PGSIZE != 0);
  size_t i;
  bool success = true;

  frame_begin_unmap (mapping);
  for (i = 0; i < pages; i++)
    {
      void *upage = (uint8_t *) mapping->base + i * PGSIZE;
      struct supplemental_page *page = spt_lookup (spt, upage);

      ASSERT (page != NULL && page->mapping == mapping);
      if (!frame_flush_mmap_page (page))
        success = false;
    }
  if (!success && !exiting)
    {
      frame_cancel_unmap (mapping);
      return false;
    }
  for (i = 0; i < pages; i++)
    {
      void *upage = (uint8_t *) mapping->base + i * PGSIZE;
      struct supplemental_page *page = spt_lookup (spt, upage);
      struct frame *frame = frame_pin (page);
      struct supplemental_page *removed;

      /* closing + drained reservations makes resident/nonresident stable.
         This teardown pin is allowed even while the SPT is destroying. */
      ASSERT (page != NULL && page->mapping == mapping);
      ASSERT ((frame != NULL) == (page->state == VM_PAGE_RESIDENT));
      frame_free (frame);
      ASSERT (page->frame == NULL && page->swap_slot == SWAP_SLOT_NONE);
      removed = spt_remove (spt, upage);
      ASSERT (removed == page);
      free (page);
    }
  list_remove (&mapping->elem);
  lock_acquire (&filesys_lock);
  file_close (mapping->file);
  lock_release (&filesys_lock);
  free (mapping);
  return success;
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
