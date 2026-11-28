#ifndef VM_PAGE_H
#define VM_PAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <hash.h>
#include "filesys/off_t.h"

struct file;
struct frame;

/* Original contents, independent of any future residency state. */
enum vm_page_origin
  {
    VM_PAGE_EXEC,
    VM_PAGE_ZERO        /* Initially zero, not necessarily zero now. */
  };

enum vm_page_state
  {
    VM_PAGE_NONRESIDENT,
    VM_PAGE_LOADING,
    VM_PAGE_RESIDENT
  };

/* Metadata only: neither frames nor files are owned by this entry. */
struct supplemental_page
  {
    void *upage;                       /* Immutable, page-aligned key. */
    enum vm_page_origin origin;
    enum vm_page_state state;
    bool writable;
    struct file *file;                 /* Borrowed; NULL for zero pages. */
    off_t offset;                      /* File offset, or 0 for zero pages. */
    size_t read_bytes;                 /* Rest of the page starts as zero. */
    struct frame *frame;               /* Borrowed; initially NULL. */
    struct hash_elem elem;
  };

struct supplemental_page_table
  {
    struct hash pages;
  };

struct supplemental_page_table *spt_create (void);
struct supplemental_page *spt_lookup (struct supplemental_page_table *,
                                      const void *uaddr);
/* PAGE must be a newly allocated, unlinked entry.  Only success transfers
   its ownership to SPT. */
bool spt_insert (struct supplemental_page_table *, struct supplemental_page *);
/* Release its frame first.  The caller owns the detached metadata. */
struct supplemental_page *spt_remove (struct supplemental_page_table *,
                                      const void *upage);
/* Accepts NULL.  Does not close files, unmap pages, or free frames. */
void spt_destroy (struct supplemental_page_table *);

/* Register initial contents without allocating a frame.  FILE is borrowed. */
bool vm_register_page (void *upage, bool writable, struct file *file,
                       off_t offset, size_t read_bytes);
/* Current owner's page only.  Success returns one pin to the caller;
   failure retains the registered metadata and releases partial resources.
   Must be called without filesys_lock. */
struct frame *vm_claim_page (struct supplemental_page *);

/* Pure stack heuristic on the original byte address, before rounding. */
bool vm_stack_access_valid (const void *uaddr, const void *user_esp);
/* Existing pages retain their permissions; missing valid stack pages start
   zeroed.  Success transfers one pin.  Failure removes only a new entry.
   NULL USER_ESP disables growth.  Must be called without filesys_lock. */
struct frame *vm_claim_user_page (const void *uaddr, bool writable,
                                  const void *user_esp);

#endif /* vm/page.h */
