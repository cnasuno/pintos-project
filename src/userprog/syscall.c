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
#ifdef VM
#include "filesys/directory.h"
#include "threads/palloc.h"
#include "vm/frame.h"
#include "vm/page.h"
#endif

static void syscall_handler (struct intr_frame *);
static bool syscall_arg_count (uint32_t, unsigned *);
static bool read_syscall_args (const struct intr_frame *, unsigned, uint32_t *);
static void syscall_abort (void) NO_RETURN;
static int syscall_read (int, void *, unsigned);
static int syscall_write (int, const void *, unsigned);
static bool user_access_valid (const void *, size_t, bool writable);
#ifdef VM
static void syscall_dispatch (struct intr_frame *);

enum user_string_result
  {
    USER_STRING_INVALID,
    USER_STRING_OK,
    USER_STRING_LONG
  };

static enum user_string_result copy_user_string (const char *, char *, size_t);
static bool pin_user_chunk (const void *, size_t, bool, struct frame **,
                            unsigned *);
static void unpin_user_chunk (struct frame **, unsigned *);
static int syscall_io (struct file *, void *, unsigned, bool reading);
#endif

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

#ifdef VM
  struct thread *cur = thread_current ();

  if (pd == NULL || cur->spt == NULL || uaddr == NULL || !is_user_vaddr (uaddr))
    return false;
  if (spt_lookup (cur->spt, uaddr) != NULL)
    return true;
  return vm_stack_access_valid (uaddr, cur->saved_user_esp)
         && pagedir_get_page (pd, uaddr) == NULL;
#else
  return uaddr != NULL && is_user_vaddr (uaddr) && pd != NULL
         && pagedir_get_page (pd, uaddr) != NULL;
#endif
}

bool
user_range_valid (const void *uaddr, size_t size)
{
  return user_access_valid (uaddr, size, false);
}

/* Logical validation does not fault pages in.  Actual VM access also needs
   claim and pin; a present mapping alone is not a lifetime guarantee. */
static bool
user_access_valid (const void *uaddr, size_t size, bool writable)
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
      if (writable)
        {
#ifdef VM
          struct supplemental_page *page;

          page = spt_lookup (thread_current ()->spt, (const void *) start);
          /* A missing entry passed the stack heuristic above and will
             be created writable only when the chunk is actually used. */
          if (page != NULL && !page->writable)
            return false;
          /* A remote eviction may remove the PTE at any time.  Check
             actual PTE permissions only after claim has returned a pin. */
#else
          if (!pagedir_is_writable (thread_current ()->pagedir,
                                    (const void *) start))
            return false;
#endif
        }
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
#ifdef VM
  return copy_user_string (ustr, NULL, 0) == USER_STRING_OK;
#else
  uintptr_t address = (uintptr_t) ustr;

  while (user_address_valid ((const void *) address))
    {
      if (*(const char *) address == '\0')
        return true;
      address++;
    }
  return false;
#endif
}

bool
copy_user_u32 (const void *uaddr, uint32_t *out)
{
  if (out == NULL || !user_range_valid (uaddr, sizeof *out))
    return false;
#ifdef VM
  {
    struct frame *frames[2];
    unsigned count;

    if (!pin_user_chunk (uaddr, sizeof *out, false, frames, &count))
      return false;
    memcpy (out, uaddr, sizeof *out);
    unpin_user_chunk (frames, &count);
  }
#else
  memcpy (out, uaddr, sizeof *out);
#endif
  return true;
}

#ifdef VM
/* A chunk is at most one page of bytes, hence at most two user pages.
   Every failure returns with no pins, including failure on its second page. */
static bool
pin_user_chunk (const void *uaddr, size_t size, bool writable,
                struct frame **frames, unsigned *count)
{
  uintptr_t address = (uintptr_t) uaddr;

  ASSERT (size > 0 && size <= PGSIZE);
  ASSERT (!lock_held_by_current_thread (&filesys_lock));
  *count = 0;
  if (!user_access_valid (uaddr, size, writable))
    return false;
  while (size > 0)
    {
      struct frame *frame;
      size_t bytes = PGSIZE - pg_ofs ((const void *) address);

      if (bytes > size)
        bytes = size;
      frame = vm_claim_user_page ((const void *) address, writable,
                                   thread_current ()->saved_user_esp);
      if (frame == NULL)
        goto fail;
      ASSERT (*count < 2);
      frames[(*count)++] = frame;
      if (writable && !pagedir_is_writable (thread_current ()->pagedir,
                                           (const void *) address))
        goto fail;
      address += bytes;
      size -= bytes;
    }
  return true;

 fail:
  unpin_user_chunk (frames, count);
  return false;
}

static void
unpin_user_chunk (struct frame **frames, unsigned *count)
{
  while (*count > 0)
    frame_unpin (frames[--*count]);
}

/* Validate through NUL even after exceeding CAPACITY.  A long valid string
   gets the syscall's ordinary failure value, not an invalid-pointer exit.
   DST == NULL requests validation without a length limit. */
static enum user_string_result
copy_user_string (const char *ustr, char *dst, size_t capacity)
{
  uintptr_t address = (uintptr_t) ustr;
  size_t copied = 0;
  bool too_long = false;

  for (;;)
    {
      struct frame *frames[2];
      unsigned count;
      const char *nul;
      size_t bytes, saved;

      if (!user_address_valid ((const void *) address))
        return USER_STRING_INVALID;
      bytes = PGSIZE - pg_ofs ((const void *) address);
      if (!pin_user_chunk ((const void *) address, bytes, false, frames, &count))
        return USER_STRING_INVALID;
      nul = memchr ((const void *) address, '\0', bytes);
      if (nul != NULL)
        bytes = (uintptr_t) nul - address + 1;
      if (dst != NULL)
        {
          saved = capacity - copied;
          if (saved > bytes)
            saved = bytes;
          memcpy (dst + copied, (const void *) address, saved);
          copied += saved;
          if (saved < bytes)
            too_long = true;
        }
      unpin_user_chunk (frames, &count);
      if (nul != NULL)
        return too_long ? USER_STRING_LONG : USER_STRING_OK;
      address += bytes;              /* Bounded by the user/kernel boundary. */
    }
}

/* The filesystem and device drivers see only a kernel buffer.  User copies
   run outside their locks through pinned user VAs, updating the user PTE's
   accessed/dirty bits in hardware.  Scratch memory is not a user frame. */
static int
syscall_io (struct file *file, void *buffer, unsigned size, bool reading)
{
  uint8_t *scratch = palloc_get_page (0);
  unsigned total = 0;
  int result;

  if (scratch == NULL)
    return -1;
  while (total < size)
    {
      uint8_t *user = (uint8_t *) buffer + total;
      unsigned chunk = size - total;
      struct frame *frames[2];
      unsigned count;
      int bytes;

      if (chunk > PGSIZE)
        chunk = PGSIZE;
      if (!pin_user_chunk (user, chunk, reading, frames, &count))
        {
          palloc_free_page (scratch);
          syscall_abort ();
        }
      if (!reading)
        {
          memcpy (scratch, user, chunk);
          unpin_user_chunk (frames, &count);
        }
      if (file != NULL)
        {
          lock_acquire (&filesys_lock);
          bytes = reading ? file_read (file, scratch, chunk)
                          : file_write (file, scratch, chunk);
          lock_release (&filesys_lock);
        }
      else if (reading)
        {
          unsigned i;

          for (i = 0; i < chunk; i++)
            scratch[i] = input_getc ();
          bytes = chunk;
        }
      else
        {
          putbuf ((const char *) scratch, chunk);
          bytes = chunk;
        }
      if (reading)
        {
          if (bytes > 0)
            memcpy (user, scratch, bytes);
          unpin_user_chunk (frames, &count);
        }
      if (bytes < 0)
        {
          result = total > 0 ? (int) total : bytes;
          goto done;
        }
      total += bytes;
      if ((unsigned) bytes < chunk)
        break;                       /* EOF or a partial write. */
    }
  result = total;
 done:
  palloc_free_page (scratch);
  return result;
}
#endif

static int
syscall_read (int fd, void *buffer, unsigned size)
{
  struct file *file = NULL;
#ifndef VM
  uint8_t *destination = buffer;
  unsigned i;
#endif

  if (fd != STDIN_FILENO)
    {
      file = process_fd_lookup (fd);
      if (file == NULL)
        return -1;
    }
  if (size == 0)
    return 0;
  //입력 전 매핑 검증
  if (!user_access_valid (buffer, size, true))
    syscall_abort ();

#ifdef VM
  return syscall_io (file, buffer, size, true);
#else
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
#endif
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

#ifdef VM
  return syscall_io (file, (void *) buffer, size, false);
#else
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
#endif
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
#ifdef VM
    case SYS_MUNMAP:
      *argc = 1;
      break;
    case SYS_MMAP:
#endif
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

#ifdef VM
/* Keep every ordinary dispatch return on the same context cleanup path. */
static void
syscall_handler (struct intr_frame *f)
{
  struct thread *cur = thread_current ();

  ASSERT (cur->saved_user_esp == NULL);
  syscall_dispatch (f);
  cur->saved_user_esp = NULL;
}

static void
syscall_dispatch (struct intr_frame *f)
#else
static void
syscall_handler (struct intr_frame *f)
#endif
{
  uint32_t number;
  uint32_t args[4];
  unsigned argc;

  if (!copy_user_u32 (f->esp, &number)
      || !syscall_arg_count (number, &argc)
      || !read_syscall_args (f, argc, args))
    syscall_abort ();

#ifdef VM
  /* Decode the call frame using existing SPT entries first.  Only the
     validated syscall body may grow a stack for its user operands. */
  thread_current ()->saved_user_esp = f->esp;
#endif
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
#ifdef VM
      {
        char *cmdline = palloc_get_page (0);
        enum user_string_result copied;

        if (cmdline == NULL)
          {
            f->eax = TID_ERROR;
            return;
          }
        copied = copy_user_string ((const char *) args[0], cmdline, PGSIZE);
        if (copied == USER_STRING_INVALID)
          {
            palloc_free_page (cmdline);
            syscall_abort ();
          }
        f->eax = copied == USER_STRING_OK ? process_execute (cmdline)
                                         : TID_ERROR;
        palloc_free_page (cmdline);
      }
#else
      if (!user_string_valid ((const char *) args[0]))
        syscall_abort ();
      f->eax = process_execute ((const char *) args[0]);
#endif
      return;
    case SYS_WAIT:
      f->eax = process_wait ((tid_t) args[0]);
      return;
    case SYS_CREATE:
      {
        const char *name = (const char *) args[0];
#ifdef VM
        char kernel_name[NAME_MAX + 1];
        enum user_string_result copied;

        copied = copy_user_string (name, kernel_name, sizeof kernel_name);
        if (copied == USER_STRING_INVALID)
          syscall_abort ();
        if (copied == USER_STRING_LONG)
          {
            f->eax = false;
            return;
          }
        name = kernel_name;
#else
        if (!user_string_valid ((const char *) args[0]))
          syscall_abort ();
#endif

        lock_acquire (&filesys_lock);
        f->eax = args[1] <= INT32_MAX
                 && filesys_create (name, (off_t) args[1]);
        lock_release (&filesys_lock);
        return;
      }
    case SYS_REMOVE:
      {
        const char *name = (const char *) args[0];
#ifdef VM
        char kernel_name[NAME_MAX + 1];
        enum user_string_result copied;

        copied = copy_user_string (name, kernel_name, sizeof kernel_name);
        if (copied == USER_STRING_INVALID)
          syscall_abort ();
        if (copied == USER_STRING_LONG)
          {
            f->eax = false;
            return;
          }
        name = kernel_name;
#else
        if (!user_string_valid ((const char *) args[0]))
          syscall_abort ();
#endif
        lock_acquire (&filesys_lock);
        f->eax = filesys_remove (name);
        lock_release (&filesys_lock);
        return;
      }
    case SYS_OPEN:
      {
        struct file *file;
        int fd;
        const char *name = (const char *) args[0];
#ifdef VM
        char kernel_name[NAME_MAX + 1];
        enum user_string_result copied;

        copied = copy_user_string (name, kernel_name, sizeof kernel_name);
        if (copied == USER_STRING_INVALID)
          syscall_abort ();
        if (copied == USER_STRING_LONG)
          {
            f->eax = -1;
            return;
          }
        name = kernel_name;
#else
        if (!user_string_valid ((const char *) args[0]))
          syscall_abort ();
#endif
        lock_acquire (&filesys_lock);
        file = filesys_open (name);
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
#ifdef VM
    case SYS_MMAP:
      f->eax = vm_mmap (process_fd_lookup ((int32_t) args[0]),
                        (void *) args[1]);
      return;
    case SYS_MUNMAP:
      if (!vm_munmap ((int32_t) args[0]))
        syscall_abort ();
      return;
#endif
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
