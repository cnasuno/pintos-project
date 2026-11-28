#include "userprog/process.h"
#include <debug.h>
#include <inttypes.h>
#include <limits.h>
#include <round.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "userprog/gdt.h"
#include "userprog/pagedir.h"
#include "userprog/tss.h"
#include "filesys/directory.h"
#include "filesys/file.h"
#include "filesys/filesys.h"
#include "threads/flags.h"
#include "threads/init.h"
#include "threads/interrupt.h"
#include "threads/malloc.h"
#include "threads/palloc.h"
#include "threads/synch.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#ifdef VM
#include "vm/frame.h"
#include "vm/page.h"
#endif

struct lock filesys_lock;

struct fd_entry
  {
    int fd;
    struct file *file;
    struct list_elem elem;
  };

//부모, 자식 각각 thread lifetime이랑 무관한 reference 소유
//부모-elem 접근, 자식-semaphore로 결과 게시
struct child_status
  {
    tid_t tid;
    int exit_status;
    bool load_success;
    struct semaphore load_done;
    struct semaphore exit_done;
    unsigned refs;
    struct lock ref_lock;
    struct list_elem elem;
  };


//thread_create 성공할 때까지 부모가 소유, 이후 자식이 소유
struct process_start_info
  {
    char *cmdline;
    struct child_status *status;
  };

static thread_func start_process NO_RETURN;
static bool load (const char *cmdline, void (**eip) (void), void **esp);
static void child_status_release (struct child_status *);
static struct fd_entry *find_fd (int fd);

//현재 프로세스의 fd 반환
//if reserved, negative, closed, unknown-NULL 반환
static struct fd_entry *
find_fd (int fd)
{
  struct list *files = &thread_current ()->open_files;
  struct list_elem *e;

  if (fd < 2)
    return NULL;
  for (e = list_begin (files); e != list_end (files); e = list_next (e))
    {
      struct fd_entry *entry = list_entry (e, struct fd_entry, elem);

      if (entry->fd == fd)
        return entry;
    }
  return NULL;
}

//독립적으로 열린 file 등록
//if 실패-caller가 소유권 유지, file close
int
process_fd_install (struct file *file)
{
  struct thread *cur = thread_current ();
  struct fd_entry *entry;

  if (file == NULL || cur->next_fd == INT_MAX)
    return -1;
  entry = malloc (sizeof *entry);
  if (entry == NULL)
    return -1;

  entry->fd = cur->next_fd++;
  entry->file = file;
  list_push_back (&cur->open_files, &entry->elem);
  return entry->fd;
}


struct file *
process_fd_lookup (int fd)
{
  struct fd_entry *entry = find_fd (fd);

  return entry != NULL ? entry->file : NULL;
}

//fd 닫고 해제
bool
process_fd_close (int fd)
{
  struct fd_entry *entry;

  ASSERT (lock_held_by_current_thread (&filesys_lock));
  entry = find_fd (fd);
  if (entry == NULL)
    return false;
  list_remove (&entry->elem);
  file_close (entry->file);
  free (entry);
  return true;
}

// 종료 시점에 일반 파일 해제
void
process_fd_close_all (void)
{
  struct list *files = &thread_current ()->open_files;

  ASSERT (lock_held_by_current_thread (&filesys_lock));
  while (!list_empty (files))
    {
      struct fd_entry *entry = list_entry (list_pop_front (files),
                                          struct fd_entry, elem);

      file_close (entry->file);
      free (entry);
    }
}

static void
child_status_release (struct child_status *status)
{
  bool last;

  lock_acquire (&status->ref_lock);
  ASSERT (status->refs > 0);
  last = --status->refs == 0;
  lock_release (&status->ref_lock);
  if (last)
    free (status);
}

/* Starts a new thread running a user program loaded from
   FILENAME.  The new thread may be scheduled (and may even exit)
   before process_execute() returns.  Returns the new process's
   thread id, or TID_ERROR if the thread cannot be created. */
tid_t
process_execute (const char *file_name) 
{
  char *fn_copy;
  const char *first;
  char name[sizeof thread_current ()->name];
  size_t i;
  struct process_start_info *start;
  struct child_status *status;
  tid_t tid;

  /* Make a copy of FILE_NAME.
     Otherwise there's a race between the caller and load(). */
  fn_copy = palloc_get_page (0);
  if (fn_copy == NULL)
    return TID_ERROR;
  if (strlcpy (fn_copy, file_name, PGSIZE) >= PGSIZE)
    {
      palloc_free_page (fn_copy);
      return TID_ERROR;
    }

  //thread 이름 추출
  first = fn_copy;
  while (*first == ' ')
    first++;
  if (*first == '\0')
    {
      palloc_free_page (fn_copy);
      return TID_ERROR;
    }
  for (i = 0; i < sizeof name - 1 && first[i] != '\0' && first[i] != ' '; i++)
    name[i] = first[i];
  name[i] = '\0';

  start = malloc (sizeof *start);
  if (start == NULL)
    {
      palloc_free_page (fn_copy);
      return TID_ERROR;
    }
  status = malloc (sizeof *status);
  if (status == NULL)
    {
      free (start);
      palloc_free_page (fn_copy);
      return TID_ERROR;
    }
  status->tid = TID_ERROR;
  status->exit_status = -1;
  status->load_success = false;
  sema_init (&status->load_done, 0);
  sema_init (&status->exit_done, 0);
  status->refs = 2;               // 부모 + reserved child reference
  lock_init (&status->ref_lock);
  start->cmdline = fn_copy;
  start->status = status;

  tid = thread_create (name, PRI_DEFAULT, start_process, start);
  if (tid == TID_ERROR)
    {
      free (start);
      palloc_free_page (fn_copy);
      child_status_release (status); // reserved child reference cancel
      child_status_release (status); // 부모 reference release
      return TID_ERROR;
    }

  list_push_back (&thread_current ()->children, &status->elem);
  sema_down (&status->load_done);
  if (!status->load_success)
    {
      list_remove (&status->elem);
      child_status_release (status);
      return TID_ERROR;
    }
  return tid;
}

/* A thread function that loads a user process and starts it
   running. */
static void
start_process (void *start_)
{
  struct process_start_info *start = start_;
  char *file_name = start->cmdline;
  struct child_status *status = start->status;
  struct intr_frame if_;
  bool success;

  thread_current ()->own_status = status;
  status->tid = thread_tid ();
  free (start);

  /* Initialize interrupt frame and load executable. */
  memset (&if_, 0, sizeof if_);
  if_.gs = if_.fs = if_.es = if_.ds = if_.ss = SEL_UDSEG;
  if_.cs = SEL_UCSEG;
  if_.eflags = FLAG_IF | FLAG_MBS;
  success = load (file_name, &if_.eip, &if_.esp);

  /* If load failed, quit. */
  palloc_free_page (file_name);
  status->load_success = success;
  sema_up (&status->load_done);
  if (!success) 
    process_terminate (-1);

  /* Start the user process by simulating a return from an
     interrupt, implemented by intr_exit (in
     threads/intr-stubs.S).  Because intr_exit takes all of its
     arguments on the stack in the form of a `struct intr_frame',
     we just point the stack pointer (%esp) to our stack frame
     and jump to it. */
  asm volatile ("movl %0, %%esp; jmp intr_exit" : : "g" (&if_) : "memory");
  NOT_REACHED ();
}

/* Waits for thread TID to die and returns its exit status.  If
   it was terminated by the kernel (i.e. killed due to an
   exception), returns -1.  If TID is invalid or if it was not a
   child of the calling process, or if process_wait() has already
   been successfully called for the given TID, returns -1
   immediately, without waiting. */
int
process_wait (tid_t child_tid)
{
  struct list *children = &thread_current ()->children;
  struct list_elem *e;

  for (e = list_begin (children); e != list_end (children); e = list_next (e))
    {
      struct child_status *status = list_entry (e, struct child_status, elem);

      if (status->tid == child_tid)
        {
          int exit_status;

          list_remove (e);
          sema_down (&status->exit_done);
          exit_status = status->exit_status;
          child_status_release (status);
          return exit_status;
        }
    }
  return -1;
}

//explicit exit, syscall validation 실패-same path 사용
//unhandled user exception-기본 상태 -1 유지
void
process_terminate (int status)
{
  struct child_status *own = thread_current ()->own_status;

  if (own != NULL)
    own->exit_status = status;
  thread_exit ();
}

/* Free the current process's resources. */
void
process_exit (void)
{
  struct thread *cur = thread_current ();
  struct child_status *own = cur->own_status;
  uint32_t *pd;

#ifdef VM
  /* Drop borrowed file references before closing the executable. */
  frame_release_all (cur);
  spt_destroy (cur->spt);
  cur->spt = NULL;
#endif

  lock_acquire (&filesys_lock);
  process_fd_close_all ();
  if (cur->executable_file != NULL)
    {
      file_allow_write (cur->executable_file);
      file_close (cur->executable_file);
      cur->executable_file = NULL;
    }
  lock_release (&filesys_lock);

  //waiting, pointer 남기지 않고 child thread 분리
  while (!list_empty (&cur->children))
    {
      struct list_elem *e = list_pop_front (&cur->children);
      child_status_release (list_entry (e, struct child_status, elem));
    }
  if (own != NULL && own->load_success)
    printf ("%s: exit(%d)\n", cur->name, own->exit_status);

  /* Destroy the current process's page directory and switch back
     to the kernel-only page directory. */
  pd = cur->pagedir;
  if (pd != NULL) 
    {
      /* Correct ordering here is crucial.  We must set
         cur->pagedir to NULL before switching page directories,
         so that a timer interrupt can't switch back to the
         process page directory.  We must activate the base page
         directory before destroying the process's page
         directory, or our active page directory will be one
         that's been freed (and cleared). */
      cur->pagedir = NULL;
      pagedir_activate (NULL);
      pagedir_destroy (pd);
    }

  if (own != NULL)
    {
      cur->own_status = NULL;
      sema_up (&own->exit_done);
      child_status_release (own);
    }
}

/* Sets up the CPU for running user code in the current
   thread.
   This function is called on every context switch. */
void
process_activate (void)
{
  struct thread *t = thread_current ();

  /* Activate thread's page tables. */
  pagedir_activate (t->pagedir);

  /* Set thread's kernel stack for use in processing
     interrupts. */
  tss_update ();
}

/* We load ELF binaries.  The following definitions are taken
   from the ELF specification, [ELF1], more-or-less verbatim.  */

/* ELF types.  See [ELF1] 1-2. */
typedef uint32_t Elf32_Word, Elf32_Addr, Elf32_Off;
typedef uint16_t Elf32_Half;

/* For use with ELF types in printf(). */
#define PE32Wx PRIx32   /* Print Elf32_Word in hexadecimal. */
#define PE32Ax PRIx32   /* Print Elf32_Addr in hexadecimal. */
#define PE32Ox PRIx32   /* Print Elf32_Off in hexadecimal. */
#define PE32Hx PRIx16   /* Print Elf32_Half in hexadecimal. */

/* Executable header.  See [ELF1] 1-4 to 1-8.
   This appears at the very beginning of an ELF binary. */
struct Elf32_Ehdr
  {
    unsigned char e_ident[16];
    Elf32_Half    e_type;
    Elf32_Half    e_machine;
    Elf32_Word    e_version;
    Elf32_Addr    e_entry;
    Elf32_Off     e_phoff;
    Elf32_Off     e_shoff;
    Elf32_Word    e_flags;
    Elf32_Half    e_ehsize;
    Elf32_Half    e_phentsize;
    Elf32_Half    e_phnum;
    Elf32_Half    e_shentsize;
    Elf32_Half    e_shnum;
    Elf32_Half    e_shstrndx;
  };

/* Program header.  See [ELF1] 2-2 to 2-4.
   There are e_phnum of these, starting at file offset e_phoff
   (see [ELF1] 1-6). */
struct Elf32_Phdr
  {
    Elf32_Word p_type;
    Elf32_Off  p_offset;
    Elf32_Addr p_vaddr;
    Elf32_Addr p_paddr;
    Elf32_Word p_filesz;
    Elf32_Word p_memsz;
    Elf32_Word p_flags;
    Elf32_Word p_align;
  };

/* Values for p_type.  See [ELF1] 2-3. */
#define PT_NULL    0            /* Ignore. */
#define PT_LOAD    1            /* Loadable segment. */
#define PT_DYNAMIC 2            /* Dynamic linking info. */
#define PT_INTERP  3            /* Name of dynamic loader. */
#define PT_NOTE    4            /* Auxiliary info. */
#define PT_SHLIB   5            /* Reserved. */
#define PT_PHDR    6            /* Program header table. */
#define PT_STACK   0x6474e551   /* Stack segment. */

/* Flags for p_flags.  See [ELF3] 2-3 and 2-4. */
#define PF_X 1          /* Executable. */
#define PF_W 2          /* Writable. */
#define PF_R 4          /* Readable. */

static bool setup_stack (void **esp);
static bool setup_arguments (char *file_name, char *save_ptr, void **esp);
static bool validate_segment (const struct Elf32_Phdr *, struct file *);
static bool load_segment (struct file *file, off_t ofs, uint8_t *upage,
                          uint32_t read_bytes, uint32_t zero_bytes,
                          bool writable);

/* Loads an ELF executable from FILE_NAME into the current thread.
   Stores the executable's entry point into *EIP
   and its initial stack pointer into *ESP.
   Returns true if successful, false otherwise. */

bool
load (const char *cmdline, void (**eip) (void), void **esp)
{
  struct thread *t = thread_current ();
  struct Elf32_Ehdr ehdr;
  struct file *file = NULL;
  char *cmdline_copy = NULL;
  char *file_name, *save_ptr;
  off_t file_ofs;
  bool success = false;
  bool filesys_locked = false;
  int i;
#ifdef VM
  struct frame *stack_frame = NULL;
#endif

  /* Allocate and activate page directory. */
  t->pagedir = pagedir_create ();
  if (t->pagedir == NULL) 
    goto done;
  process_activate ();

#ifdef VM
  t->spt = spt_create ();
  if (t->spt == NULL)
    goto done;
#endif

  /* 실행 파일 이름 파싱, 나머지 인자 보관 */
  cmdline_copy = palloc_get_page (0);
  if (cmdline_copy == NULL)
    goto done;
  if (strlcpy (cmdline_copy, cmdline, PGSIZE) >= PGSIZE)
    goto done;
  file_name = strtok_r (cmdline_copy, " ", &save_ptr);
  if (file_name == NULL)
    goto done;

  /* Open executable file. */
  lock_acquire (&filesys_lock);
  filesys_locked = true;
  file = filesys_open (file_name);
  if (file == NULL) 
    {
      printf ("load: %s: open failed\n", file_name);
      goto done; 
    }

  /* Read and verify executable header. */
  if (file_read (file, &ehdr, sizeof ehdr) != sizeof ehdr
      || memcmp (ehdr.e_ident, "\177ELF\1\1\1", 7)
      || ehdr.e_type != 2
      || ehdr.e_machine != 3
      || ehdr.e_version != 1
      || ehdr.e_phentsize != sizeof (struct Elf32_Phdr)
      || ehdr.e_phnum > 1024) 
    {
      printf ("load: %s: error loading executable\n", file_name);
      goto done; 
    }

  /* Read program headers. */
  file_ofs = ehdr.e_phoff;
  for (i = 0; i < ehdr.e_phnum; i++) 
    {
      struct Elf32_Phdr phdr;

      if (file_ofs < 0 || file_ofs > file_length (file))
        goto done;
      file_seek (file, file_ofs);

      if (file_read (file, &phdr, sizeof phdr) != sizeof phdr)
        goto done;
      file_ofs += sizeof phdr;
      switch (phdr.p_type) 
        {
        case PT_NULL:
        case PT_NOTE:
        case PT_PHDR:
        case PT_STACK:
        default:
          /* Ignore this segment. */
          break;
        case PT_DYNAMIC:
        case PT_INTERP:
        case PT_SHLIB:
          goto done;
        case PT_LOAD:
          if (validate_segment (&phdr, file)) 
            {
              bool writable = (phdr.p_flags & PF_W) != 0;
              uint32_t file_page = phdr.p_offset & ~PGMASK;
              uint32_t mem_page = phdr.p_vaddr & ~PGMASK;
              uint32_t page_offset = phdr.p_vaddr & PGMASK;
              uint32_t read_bytes, zero_bytes;
              if (phdr.p_filesz > 0)
                {
                  /* Normal segment.
                     Read initial part from disk and zero the rest. */
                  read_bytes = page_offset + phdr.p_filesz;
                  zero_bytes = (ROUND_UP (page_offset + phdr.p_memsz, PGSIZE)
                                - read_bytes);
                }
              else 
                {
                  /* Entirely zero.
                     Don't read anything from disk. */
                  read_bytes = 0;
                  zero_bytes = ROUND_UP (page_offset + phdr.p_memsz, PGSIZE);
                }
              if (!load_segment (file, file_page, (void *) mem_page,
                                 read_bytes, zero_bytes, writable))
                goto done;
            }
          else
            goto done;
          break;
        }
    }

  /* Set up stack. */
  if (!setup_stack (esp))
    goto done;
#ifdef VM
  /* setup_stack transfers its initial pin until argument construction ends. */
  stack_frame = spt_lookup (t->spt, (uint8_t *) PHYS_BASE - PGSIZE)->frame;
#endif
  if (!setup_arguments (file_name, save_ptr, esp))
    goto done;

  /* Start address. */
  *eip = (void (*) (void)) ehdr.e_entry;

  success = true;

 done:
  /* We arrive here whether the load is successful or not. */
#ifdef VM
  if (stack_frame != NULL)
    frame_unpin (stack_frame);
  if (!success)
    {
      /* FILE is still owned by this loader until it is closed below. */
      frame_release_all (t);
      spt_destroy (t->spt);
      t->spt = NULL;
    }
#endif
  if (filesys_locked)
    {
      if (success)
        {
          file_deny_write (file);
          t->executable_file = file;
          file = NULL;               
        }
      file_close (file);
      lock_release (&filesys_lock);
    }
  if (cmdline_copy != NULL)
    palloc_free_page (cmdline_copy);
  return success;
}

/* load() helpers. */

static bool install_page (void *upage, void *kpage, bool writable);
#ifdef VM
static struct frame *load_eager_page (void *upage, bool writable,
                                      struct file *, off_t, size_t read_bytes);
#endif

/* Checks whether PHDR describes a valid, loadable segment in
   FILE and returns true if so, false otherwise. */
static bool
validate_segment (const struct Elf32_Phdr *phdr, struct file *file) 
{
  ASSERT (lock_held_by_current_thread (&filesys_lock));
  /* p_offset and p_vaddr must have the same page offset. */
  if ((phdr->p_offset & PGMASK) != (phdr->p_vaddr & PGMASK)) 
    return false; 

  /* p_offset must point within FILE. */
  if (phdr->p_offset > (Elf32_Off) file_length (file)) 
    return false;

  /* p_memsz must be at least as big as p_filesz. */
  if (phdr->p_memsz < phdr->p_filesz) 
    return false; 

  /* The segment must not be empty. */
  if (phdr->p_memsz == 0)
    return false;
  
  /* The virtual memory region must both start and end within the
     user address space range. */
  if (!is_user_vaddr ((void *) phdr->p_vaddr))
    return false;
  if (!is_user_vaddr ((void *) (phdr->p_vaddr + phdr->p_memsz)))
    return false;

  /* The region cannot "wrap around" across the kernel virtual
     address space. */
  if (phdr->p_vaddr + phdr->p_memsz < phdr->p_vaddr)
    return false;

  /* Disallow mapping page 0.
     Not only is it a bad idea to map page 0, but if we allowed
     it then user code that passed a null pointer to system calls
     could quite likely panic the kernel by way of null pointer
     assertions in memcpy(), etc. */
  if (phdr->p_vaddr < PGSIZE)
    return false;

  /* It's okay. */
  return true;
}

/* Loads a segment starting at offset OFS in FILE at address
   UPAGE.  In total, READ_BYTES + ZERO_BYTES bytes of virtual
   memory are initialized, as follows:

        - READ_BYTES bytes at UPAGE must be read from FILE
          starting at offset OFS.

        - ZERO_BYTES bytes at UPAGE + READ_BYTES must be zeroed.

   The pages initialized by this function must be writable by the
   user process if WRITABLE is true, read-only otherwise.

   Return true if successful, false if a memory allocation error
   or disk read error occurs. */
static bool
load_segment (struct file *file, off_t ofs, uint8_t *upage,
              uint32_t read_bytes, uint32_t zero_bytes, bool writable) 
{
  ASSERT ((read_bytes + zero_bytes) % PGSIZE == 0);
  ASSERT (pg_ofs (upage) == 0);
  ASSERT (ofs % PGSIZE == 0);
  ASSERT (lock_held_by_current_thread (&filesys_lock));

  file_seek (file, ofs);
  while (read_bytes > 0 || zero_bytes > 0) 
    {
      /* Calculate how to fill this page.
         We will read PAGE_READ_BYTES bytes from FILE
         and zero the final PAGE_ZERO_BYTES bytes. */
      size_t page_read_bytes = read_bytes < PGSIZE ? read_bytes : PGSIZE;
      size_t page_zero_bytes = PGSIZE - page_read_bytes;

#ifdef VM
      struct frame *frame = load_eager_page (upage, writable, file, ofs,
                                             page_read_bytes);
      if (frame == NULL)
        return false;
      frame_unpin (frame);
#else
      /* Get a page of memory. */
      uint8_t *kpage = palloc_get_page (PAL_USER);
      if (kpage == NULL)
        return false;

      /* Load this page. */
      if (file_read (file, kpage, page_read_bytes) != (int) page_read_bytes)
        {
          palloc_free_page (kpage);
          return false; 
        }
      memset (kpage + page_read_bytes, 0, page_zero_bytes);

      /* Add the page to the process's address space. */
      if (!install_page (upage, kpage, writable)) 
        {
          palloc_free_page (kpage);
          return false; 
        }
#endif

      /* Advance. */
#ifdef VM
      ofs += page_read_bytes;
#endif
      read_bytes -= page_read_bytes;
      zero_bytes -= page_zero_bytes;
      upage += PGSIZE;
    }
  return true;
}

/* Create a minimal stack by mapping a zeroed page at the top of
   user virtual memory. */
static bool
setup_stack (void **esp) 
{
#ifdef VM
  struct frame *frame;

  frame = load_eager_page ((uint8_t *) PHYS_BASE - PGSIZE, true, NULL, 0, 0);
  if (frame == NULL)
    return false;
  *esp = PHYS_BASE;
  return true;                        /* Keep its pin for setup_arguments. */
#else
  uint8_t *kpage;
  bool success = false;

  kpage = palloc_get_page (PAL_USER | PAL_ZERO);
  if (kpage != NULL) 
    {
      success = install_page (((uint8_t *) PHYS_BASE) - PGSIZE, kpage, true);
      if (success)
        *esp = PHYS_BASE;
      else
        palloc_free_page (kpage);
    }
  return success;
#endif
}

/* setup_stack이 할당한 페이지에 초기 인자 추가
   FILE_NAME: 첫 번째 토큰
   SAVE_PTR: 나머지 명령줄 내용 유지
   임시 배열-커널 토큰 주소->argv에 저장될 사용자 스택 주소 저장 */
static bool
setup_arguments (char *file_name, char *save_ptr, void **esp)
{
  char **argv;
  char *token;
  uint8_t *sp = *esp;
  char **user_argv;
  size_t string_bytes = 0;
  size_t padding;
  int argc = 0;
  int i;
  bool success = false;

  argv = palloc_get_page (0);
  if (argv == NULL)
    return false;

  for (token = file_name; token != NULL;
       token = strtok_r (NULL, " ", &save_ptr))
    {
      if ((size_t) argc == PGSIZE / sizeof *argv)
        goto done;
      argv[argc++] = token;
      string_bytes += strlen (token) + 1;
    }


  if (ROUND_UP (string_bytes, sizeof (uint32_t))
      + (argc + 4) * sizeof (uint32_t) > PGSIZE)
    goto done;

  for (i = argc - 1; i >= 0; i--)
    {
      size_t length = strlen (argv[i]) + 1;
      sp -= length;
      memcpy (sp, argv[i], length);
      argv[i] = (char *) sp;
    }

  padding = (uintptr_t) sp % sizeof (uint32_t);
  sp -= padding;
  memset (sp, 0, padding);

  sp -= sizeof (char *);
  *(char **) sp = NULL;
  for (i = argc - 1; i >= 0; i--)
    {
      sp -= sizeof (char *);
      *(char **) sp = argv[i];
    }

  user_argv = (char **) sp;
  sp -= sizeof (char **);
  *(char ***) sp = user_argv;
  sp -= sizeof (int);
  *(int *) sp = argc;
  sp -= sizeof (void *);
  *(void **) sp = NULL;

  *esp = sp;
  success = true;

 done:
  palloc_free_page (argv);
  return success;
}

/* Adds a mapping from user virtual address UPAGE to kernel
   virtual address KPAGE to the page table.
   If WRITABLE is true, the user process may modify the page;
   otherwise, it is read-only.
   UPAGE must not already be mapped.
   KPAGE should probably be a page obtained from the user pool
   with palloc_get_page().
   Returns true on success, false if UPAGE is already mapped or
   if memory allocation fails. */
static bool
install_page (void *upage, void *kpage, bool writable)
{
  struct thread *t = thread_current ();

  /* Verify that there's not already a page at that virtual
     address, then map our page there. */
  return (pagedir_get_page (t->pagedir, upage) == NULL
          && pagedir_set_page (t->pagedir, upage, kpage, writable));
}

#ifdef VM
/* Construct the SPT/frame connection before eager I/O.  Success returns
   the allocation pin; failure removes only this new entry and frame. */
static struct frame *
load_eager_page (void *upage, bool writable, struct file *file,
                 off_t offset, size_t read_bytes)
{
  struct supplemental_page_table *spt = thread_current ()->spt;
  struct supplemental_page *page = malloc (sizeof *page);
  struct frame *frame = NULL;
  struct supplemental_page *removed;

  ASSERT (read_bytes <= PGSIZE);
  if (page == NULL)
    return NULL;
  page->upage = upage;
  page->origin = read_bytes > 0 ? VM_PAGE_EXEC : VM_PAGE_ZERO;
  page->writable = writable;
  page->file = read_bytes > 0 ? file : NULL;
  page->offset = read_bytes > 0 ? offset : 0;
  page->read_bytes = read_bytes;
  page->frame = NULL;
  if (!spt_insert (spt, page))
    {
      free (page);
      return NULL;
    }
  frame = frame_alloc (page, read_bytes == 0);
  if (frame == NULL)
    goto fail;
  if (read_bytes > 0)
    {
      if (file_read (file, frame->kpage, read_bytes) != (int) read_bytes)
        goto fail;
      memset ((uint8_t *) frame->kpage + read_bytes, 0, PGSIZE - read_bytes);
    }
  if (!install_page (upage, frame->kpage, writable))
    goto fail;
  return frame;

 fail:
  frame_free (frame);
  removed = spt_remove (spt, upage);
  ASSERT (removed == page);
  free (removed);
  return NULL;
}
#endif
