#include "userprog/syscall.h"
#include <stdio.h>
#include <string.h>
#include <syscall-nr.h>
#include "devices/input.h"
#include "devices/shutdown.h"
#include "filesys/file.h"
#include "filesys/filesys.h"
#include "userprog/pagedir.h"
#include "userprog/process.h"
#include "threads/interrupt.h"
#include "threads/synch.h"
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
  lock_init (&filesys_lock);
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
  struct file *file = NULL;
  uint8_t *destination = buffer;
  unsigned i;

  if (fd != STDIN_FILENO)
    {
      file = process_fd_lookup (fd);
      if (file == NULL)
        return -1;
    }
  if (size == 0)
    return 0;
  //입력 전 매핑 검증
  if (!user_range_valid (buffer, size))
    syscall_abort ();

  if (file != NULL)
    {
      int bytes_read;

      lock_acquire (&filesys_lock);
      bytes_read = file_read (file, buffer, (off_t) size);
      lock_release (&filesys_lock);
      return bytes_read;
    }

  for (i = 0; i < size; i++)
    destination[i] = input_getc ();
  return size;
}

static int
syscall_write (int fd, const void *buffer, unsigned size)
{
  struct file *file = NULL;

  if (fd != STDOUT_FILENO)
    {
      file = process_fd_lookup (fd);
      if (file == NULL)
        return -1;
    }
  if (size == 0)
    return 0;
  if (!user_range_valid (buffer, size))
    syscall_abort ();

  if (file != NULL)
    {
      int bytes_written;

      lock_acquire (&filesys_lock);
      bytes_written = file_write (file, buffer, (off_t) size);
      lock_release (&filesys_lock);
      return bytes_written;
    }

  putbuf (buffer, size);
  return size;
}


//양수 아닌 input-0 리턴
int
fibonacci (int n)
{
  uint32_t previous = 0;
  uint32_t current = 1;
  int i;

  if (n <= 0)
    return 0;
  for (i = 1; i < n; i++)
    {
      uint32_t next = previous + current;
      previous = current;
      current = next;
    }
  return (int32_t) current;
}

int
max_of_four_int (int a, int b, int c, int d)
{
  int maximum = a;

  if (b > maximum)
    maximum = b;
  if (c > maximum)
    maximum = c;
  if (d > maximum)
    maximum = d;
  return maximum;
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
    case SYS_FIBONACCI:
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
    case SYS_MAX_OF_FOUR_INT:
      *argc = 4;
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

  if (argc > 4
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
  uint32_t args[4];
  unsigned argc;

  if (!copy_user_u32 (f->esp, &number)
      || !syscall_arg_count (number, &argc)
      || !read_syscall_args (f, argc, args))
    syscall_abort ();

  switch (number)
    {
    case SYS_FIBONACCI:
      f->eax = fibonacci ((int32_t) args[0]);
      return;
    case SYS_MAX_OF_FOUR_INT:
      f->eax = max_of_four_int ((int32_t) args[0], (int32_t) args[1],
                               (int32_t) args[2], (int32_t) args[3]);
      return;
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
      if (!user_string_valid ((const char *) args[0]))
        syscall_abort ();

      lock_acquire (&filesys_lock);
      f->eax = args[1] <= INT32_MAX
               && filesys_create ((const char *) args[0], (off_t) args[1]);
      lock_release (&filesys_lock);
      return;
    case SYS_REMOVE:
      if (!user_string_valid ((const char *) args[0]))
        syscall_abort ();
      lock_acquire (&filesys_lock);
      f->eax = filesys_remove ((const char *) args[0]);
      lock_release (&filesys_lock);
      return;
    case SYS_OPEN:
      {
        struct file *file;
        int fd;

        if (!user_string_valid ((const char *) args[0]))
          syscall_abort ();
        lock_acquire (&filesys_lock);
        file = filesys_open ((const char *) args[0]);
        if (file == NULL)
          {
            lock_release (&filesys_lock);
            f->eax = -1;
            return;
          }
        fd = process_fd_install (file);
        /* Install transfers ownership only on success. */
        if (fd == -1)
          file_close (file);
        lock_release (&filesys_lock);
        f->eax = fd;
        return;
      }
    case SYS_FILESIZE:
      {
        struct file *file = process_fd_lookup ((int32_t) args[0]);

        lock_acquire (&filesys_lock);
        f->eax = file != NULL ? file_length (file) : -1;
        lock_release (&filesys_lock);
        return;
      }
    case SYS_READ:
      f->eax = syscall_read ((int32_t) args[0], (void *) args[1], args[2]);
      return;
    case SYS_WRITE:
      f->eax = syscall_write ((int32_t) args[0], (const void *) args[1], args[2]);
      return;
    case SYS_SEEK:
      {
        struct file *file = process_fd_lookup ((int32_t) args[0]);

        if (file != NULL && args[1] <= INT32_MAX)
          {
            lock_acquire (&filesys_lock);
            file_seek (file, (off_t) args[1]);
            lock_release (&filesys_lock);
          }
        return;
      }
    case SYS_TELL:
      {
        struct file *file = process_fd_lookup ((int32_t) args[0]);

        lock_acquire (&filesys_lock);
        f->eax = file != NULL ? file_tell (file) : -1;
        lock_release (&filesys_lock);
        return;
      }
    case SYS_CLOSE:
      lock_acquire (&filesys_lock);
      process_fd_close ((int32_t) args[0]);
      lock_release (&filesys_lock);
      return;
    default:
      syscall_abort ();
    }


  syscall_abort ();
}
