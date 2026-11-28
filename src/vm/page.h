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

/* Metadata only: neither frames nor files are owned by this entry. */
struct supplemental_page
  {
    void *upage;                       /* Immutable, page-aligned key. */
    enum vm_page_origin origin;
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

#endif /* vm/page.h */
