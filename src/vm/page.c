#include "vm/page.h"
#include <stdint.h>
#include "threads/malloc.h"
#include "threads/vaddr.h"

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
      free (spt);
    }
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
  ASSERT (page->frame == NULL);
  free (page);
}
