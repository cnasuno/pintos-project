#include "userprog/syscall.h"
#include <stdio.h>
#include <string.h>
#include <syscall-nr.h>
#include "devices/input.h"
#include "devices/shutdown.h"
#include "userprog/pagedir.h"
#include "userprog/process.h"
#include "threads/interrupt.h"
#include "threads/thread.h"
#include "threads/vaddr.h"

static void syscall_handler (struct intr_frame *);
static bool syscall_arg_count (uint32_t, unsigned *);
static bool read_syscall_args (const struct intr_frame *, unsigned, uint32_t *);
static void syscall_abort (void) NO_RETURN;
static int syscall_read (int, void *, unsigned);
static int syscall_write (int, const void *, unsigned);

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

static int
syscall_read (int fd, void *buffer, unsigned size)
{
  uint8_t *destination = buffer;
  unsigned i;

  if (fd != STDIN_FILENO)
    return -1;
  if (size == 0)
    return 0;
  //입력 전 매핑 검증
  if (!user_range_valid (buffer, size))
    syscall_abort ();

  for (i = 0; i < size; i++)
    destination[i] = input_getc ();
  return size;
}

static int
syscall_write (int fd, const void *buffer, unsigned size)
{
  if (fd != STDOUT_FILENO)
    return -1;
  if (size == 0)
    return 0;
  if (!user_range_valid (buffer, size))
    syscall_abort ();

  putbuf (buffer, size);
  return size;
}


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


// 인자 주소 계산 전 필수 스택 범위 검증
// 포인터 타입 인자-복사 수행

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

// 커널 abort
static void
syscall_abort (void)
{
  process_terminate (-1);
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
      shutdown_power_off ();
    case SYS_EXIT:
      process_terminate ((int32_t) args[0]);
    case SYS_EXEC:
      if (!user_string_valid ((const char *) args[0]))
        syscall_abort ();
      f->eax = process_execute ((const char *) args[0]);
      return;
    case SYS_WAIT:
      f->eax = process_wait ((tid_t) args[0]);
      return;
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
      f->eax = syscall_read ((int32_t) args[0], (void *) args[1], args[2]);
      return;
    case SYS_WRITE:
      f->eax = syscall_write ((int32_t) args[0], (const void *) args[1], args[2]);
      return;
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


  syscall_abort ();
}
