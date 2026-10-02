#include "userprog/syscall.h"
#include <stdio.h>
#include <string.h>
#include <syscall-nr.h>
#include "userprog/pagedir.h"
#include "threads/interrupt.h"
#include "threads/thread.h"
#include "threads/vaddr.h"

static void syscall_handler (struct intr_frame *);

void
syscall_init (void) 
{
  intr_register_int (0x30, 3, INTR_ON, syscall_handler, "syscall");
}

bool
user_address_valid (const void *uaddr)
{
  uint32_t *pd = thread_current ()->pagedir;

  return uaddr != NULL && is_user_vaddr (uaddr) && pd != NULL
         && pagedir_get_page (pd, uaddr) != NULL;
}

bool
user_range_valid (const void *uaddr, size_t size)
{
  uintptr_t start = (uintptr_t) uaddr;

  if (uaddr == NULL || !is_user_vaddr (uaddr)
      || size > (uintptr_t) PHYS_BASE - start)
    return false;

  for (;;)
    {
      size_t page_bytes;

      if (!user_address_valid ((const void *) start))
        return false;
      page_bytes = PGSIZE - pg_ofs ((const void *) start);
      if (size <= page_bytes)
        return true;

      size -= page_bytes;
      start += page_bytes;
    }
}

bool
user_string_valid (const char *ustr)
{
  uintptr_t address = (uintptr_t) ustr;

  while (user_address_valid ((const void *) address))
    {
      if (*(const char *) address == '\0')
        return true;
      address++;
    }
  return false;
}

bool
copy_user_u32 (const void *uaddr, uint32_t *out)
{
  if (out == NULL || !user_range_valid (uaddr, sizeof *out))
    return false;
  memcpy (out, uaddr, sizeof *out);
  return true;
}

static void
syscall_handler (struct intr_frame *f UNUSED) 
{
  printf ("system call!\n");
  thread_exit ();
}
