#ifndef VM_PAGE_H
#define VM_PAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <hash.h>
#include <list.h>
#include "filesys/off_t.h"
#include "vm/swap.h"

struct file;
struct frame;

/* Original contents, independent of any future residency state. */
enum vm_page_origin
  {
    VM_PAGE_EXEC,
    VM_PAGE_ZERO,       /* Initially zero, not necessarily zero now. */
    VM_PAGE_MMAP
  };

enum vm_page_state
  {
    VM_PAGE_NONRESIDENT,
    VM_PAGE_LOADING,
    VM_PAGE_RESIDENT,
    VM_PAGE_EVICTING
  };

/* Owned by the process SPT.  FILE owns one independent reopen reference;
   entries borrow this record until all their frame I/O has completed. */
struct vm_mapping
  {
    int id;
    void *base;
    off_t length;
    struct file *file;
    bool closing;                      /* Protected by frame_lock. */
    struct list_elem elem;
  };

/* Owns metadata and any swap slot; frames and files are borrowed. */
struct supplemental_page
  {
    void *upage;                       /* Immutable, page-aligned key. */
    enum vm_page_origin origin;
    enum vm_page_state state;
    bool writable;
    bool private_copy;                 /* Contents must survive re-eviction. */
    size_t swap_slot;                   /* Owned slot, or SWAP_SLOT_NONE. */
    struct file *file;                 /* Borrowed; NULL for zero pages. */
    off_t offset;                      /* File offset, or 0 for zero pages. */
    size_t read_bytes;                 /* Rest of the page starts as zero. */
    struct frame *frame;               /* Borrowed; initially NULL. */
    struct vm_mapping *mapping;         /* Borrowed; NULL except for MMAP. */
    struct hash_elem elem;
  };

struct supplemental_page_table
  {
    struct hash pages;
    struct list mappings;               /* Owner-only mapping table. */
    int next_mapid;
    bool destroying;                 /* Protected by frame_lock. */
  };

struct supplemental_page_table *spt_create (void);
struct supplemental_page *spt_lookup (struct supplemental_page_table *,
                                      const void *uaddr);
/* PAGE must be a newly allocated, unlinked entry.  Only success transfers
   its ownership to SPT. */
bool spt_insert (struct supplemental_page_table *, struct supplemental_page *);
/* Release its frame first.  The caller owns the detached metadata and
   any swap slot, and must release both. */
struct supplemental_page *spt_remove (struct supplemental_page_table *,
                                      const void *upage);
/* Accepts NULL.  Frees slots/metadata, but not files, PTEs, or frames. */
void spt_destroy (struct supplemental_page_table *);

/* Register initial contents without allocating a frame.  FILE is borrowed. */
bool vm_register_page (void *upage, bool writable, struct file *file,
                       off_t offset, size_t read_bytes);
/* Current owner's page only.  Success returns one pin to the caller;
   failure retains the registered metadata and releases partial resources.
   Must be called without filesys_lock. */
struct frame *vm_claim_page (struct supplemental_page *);

/* SOURCE is borrowed; success owns a separate file_reopen reference.
   No frame allocation, and no filesys_lock held by the caller. */
int vm_mmap (struct file *source, void *addr);
/* Unknown IDs are no-ops.  False means write-back failed and the mapping
   is retained.  The syscall terminates after releasing all locks. */
bool vm_munmap (int mapid);
/* Exit-only, after frame_begin_destroy.  Best-effort write-back on error;
   always removes all mappings, and reports whether every write completed. */
bool vm_unmap_all (void);

/* Pure stack heuristic on the original byte address, before rounding. */
bool vm_stack_access_valid (const void *uaddr, const void *user_esp);
/* Existing pages retain their permissions; missing valid stack pages start
   zeroed.  Success transfers one pin.  Failure removes only a new entry.
   NULL USER_ESP disables growth.  Must be called without filesys_lock. */
struct frame *vm_claim_user_page (const void *uaddr, bool writable,
                                  const void *user_esp);

#endif /* vm/page.h */
