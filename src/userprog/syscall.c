#include "userprog/syscall.h"
#include <stdio.h>
#include <string.h>
#include <syscall-nr.h>
#include "userprog/pagedir.h"
#include "threads/interrupt.h"
#include "threads/thread.h"
#include "threads/vaddr.h"

static void syscall_handler (struct intr_frame *);
static bool syscall_arg_count (uint32_t, unsigned *);
static bool read_syscall_args (const struct intr_frame *, unsigned, uint32_t *);
static void syscall_abort (void) NO_RETURN;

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

/* Only recognize the calls in the current user-program assignment. */
static bool
syscall_arg_count (uint32_t number, unsigned *argc)
{
  switch (number)
    {
    case SYS_HALT:
      *argc = 0;
      break;
    case SYS_EXIT:
    case SYS_EXEC:
    case SYS_WAIT:
    case SYS_REMOVE:
    case SYS_OPEN:
    case SYS_FILESIZE:
    case SYS_TELL:
    case SYS_CLOSE:
      *argc = 1;
      break;
    case SYS_CREATE:
    case SYS_SEEK:
      *argc = 2;
      break;
    case SYS_READ:
    case SYS_WRITE:
      *argc = 3;
      break;
    default:
      return false;
    }
  return true;
}

/* Validate the required stack range before computing argument addresses.
   Pointer-valued arguments are only copied here, not dereferenced. */
static bool
read_syscall_args (const struct intr_frame *f, unsigned argc, uint32_t *args)
{
  uintptr_t stack = (uintptr_t) f->esp;
  unsigned i;

  if (argc > 3
      || !user_range_valid (f->esp, (argc + 1) * sizeof (uint32_t)))
    return false;

  for (i = 0; i < argc; i++)
    if (!copy_user_u32 ((const void *) (stack + (i + 1) * sizeof (uint32_t)),
                        &args[i]))
      return false;
  return true;
}

/* Minimal kernel-side abort.  Exit status and messages belong to Stage 4. */
static void
syscall_abort (void)
{
  thread_exit ();
}

static void
syscall_handler (struct intr_frame *f)
{
  uint32_t number;
  uint32_t args[3];
  unsigned argc;

  if (!copy_user_u32 (f->esp, &number)
      || !syscall_arg_count (number, &argc)
      || !read_syscall_args (f, argc, args))
    syscall_abort ();

  switch (number)
    {
    case SYS_HALT:
      /* TODO (Stage 4): power off. */
      break;
    case SYS_EXIT:
      /* TODO (Stage 4): exit with args[0]. */
      break;
    case SYS_EXEC:
      /* TODO (Stage 4): execute the command at args[0]. */
      break;
    case SYS_WAIT:
      /* TODO (Stage 4): wait for the child in args[0]. */
      break;
    case SYS_CREATE:
      /* TODO (Stage 5): create the file at args[0], size args[1]. */
      break;
    case SYS_REMOVE:
      /* TODO (Stage 5): remove the file at args[0]. */
      break;
    case SYS_OPEN:
      /* TODO (Stage 5): open the file at args[0]. */
      break;
    case SYS_FILESIZE:
      /* TODO (Stage 5): get the size of descriptor args[0]. */
      break;
    case SYS_READ:
      /* TODO (Stages 4/5): read args[2] bytes into args[1] from args[0]. */
      break;
    case SYS_WRITE:
      /* TODO (Stages 4/5): write args[2] bytes from args[1] to args[0]. */
      break;
    case SYS_SEEK:
      /* TODO (Stage 5): seek descriptor args[0] to args[1]. */
      break;
    case SYS_TELL:
      /* TODO (Stage 5): get the position of descriptor args[0]. */
      break;
    case SYS_CLOSE:
      /* TODO (Stage 5): close descriptor args[0]. */
      break;
    default:
      syscall_abort ();
    }

  /* Recognized calls have no implementation yet. */
  syscall_abort ();
}
