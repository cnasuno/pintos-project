#include "vm/swap.h"
#include <bitmap.h>
#include <debug.h>
#include "devices/block.h"
#include "threads/interrupt.h"
#include "threads/synch.h"
#include "threads/vaddr.h"
#include "userprog/process.h"

#define SECTORS_PER_PAGE (PGSIZE / BLOCK_SECTOR_SIZE)

static struct block *swap_device;     /* Borrowed for the kernel lifetime. */
static struct bitmap *swap_used;      /* One bit per complete page slot. */
static struct lock swap_lock;         /* Bitmap and whole-page I/O. */

static void check_buffer (const void *);

bool
swap_init (void)
{
  struct block *device = block_get_role (BLOCK_SWAP);
  struct bitmap *used;
  size_t slots;

  ASSERT (SECTORS_PER_PAGE == 8 && PGSIZE % BLOCK_SECTOR_SIZE == 0);
  lock_init (&swap_lock);
  if (device == NULL)
    return false;
  slots = block_size (device) / SECTORS_PER_PAGE;
  if (slots == 0)
    return false;
  used = bitmap_create (slots);
  if (used == NULL)
    return false;
  /* Publish only a complete initialization. */
  swap_device = device;
  swap_used = used;
  return true;
}

size_t
swap_out (const void *kpage)
{
  size_t slot;
  size_t i;

  check_buffer (kpage);
  lock_acquire (&swap_lock);
  if (swap_used == NULL)
    {
      lock_release (&swap_lock);
      return SWAP_SLOT_NONE;
    }
  slot = bitmap_scan_and_flip (swap_used, 0, 1, false);
  if (slot != BITMAP_ERROR)
    for (i = 0; i < SECTORS_PER_PAGE; i++)
      block_write (swap_device, (block_sector_t) (slot * SECTORS_PER_PAGE + i),
                   (const uint8_t *) kpage + i * BLOCK_SECTOR_SIZE);
  lock_release (&swap_lock);
  return slot;                       /* BITMAP_ERROR equals NONE. */
}

void
swap_in (size_t slot, void *kpage)
{
  size_t i;

  check_buffer (kpage);
  lock_acquire (&swap_lock);
  ASSERT (swap_used != NULL && slot < bitmap_size (swap_used));
  ASSERT (bitmap_test (swap_used, slot));
  for (i = 0; i < SECTORS_PER_PAGE; i++)
    block_read (swap_device, (block_sector_t) (slot * SECTORS_PER_PAGE + i),
                (uint8_t *) kpage + i * BLOCK_SECTOR_SIZE);
  lock_release (&swap_lock);          /* Caller still owns the slot. */
}

void
swap_free (size_t slot)
{
  if (slot == SWAP_SLOT_NONE)
    return;
  ASSERT (!intr_context () && intr_get_level () == INTR_ON);
  ASSERT (!lock_held_by_current_thread (&filesys_lock));
  lock_acquire (&swap_lock);
  ASSERT (swap_used != NULL && slot < bitmap_size (swap_used));
  ASSERT (bitmap_test (swap_used, slot));
  bitmap_reset (swap_used, slot);
  lock_release (&swap_lock);
}

static void
check_buffer (const void *kpage)
{
  ASSERT (kpage != NULL && is_kernel_vaddr (kpage) && pg_ofs (kpage) == 0);
  ASSERT (!intr_context () && intr_get_level () == INTR_ON);
  ASSERT (!lock_held_by_current_thread (&filesys_lock));
}
