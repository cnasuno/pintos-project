# Pintos Project 1 - Codex Instructions

## 1. Project Context

This repository is for CSE4070 Operating Systems, Fall 2026, Project #1: User Program.

The goal of this project is to make Pintos correctly execute user programs.

Work must follow the requirements from the course Project #1 slides and the provided Pintos source/tests.

Do not replace the assignment with a generic Pintos implementation found elsewhere.

Before modifying code:
1. inspect the existing implementation,
2. identify what is already provided,
3. identify what the assignment requires us to implement,
4. explain the planned changes,
5. wait for an explicit request to modify code unless the user already asked for implementation.


## 2. Learning-Oriented Workflow

The student wants to understand the Pintos code while implementing the assignment.

Therefore:

- Do not immediately rewrite large parts of the project.
- Preserve the existing Pintos design as much as possible.
- Prefer minimal changes.
- Explain relevant control flow before implementation.
- Clearly distinguish:
  - provided Pintos code,
  - assignment-required implementation,
  - helper code added by us.
- When changing a data structure, explain why every new field is necessary.
- When changing synchronization behavior, explain what race condition it prevents.
- Do not perform unrelated refactoring.
- Do not optimize code merely for style.
- Do not hide failures by weakening or modifying tests.

For each development stage, use:

ANALYZE -> DESIGN -> IMPLEMENT -> BUILD -> TEST -> REVIEW


## 3. Files and Scope

Primary files that may need modification for this project include:

### src/userprog
- process.c
- process.h
- syscall.c
- syscall.h

### src/threads
- thread.c
- thread.h

### src/lib
- syscall-nr.h
- user/syscall.c
- user/syscall.h

Other files such as the following may be inspected for reference:

- userprog/pagedir.c
- userprog/pagedir.h
- userprog/exception.c
- userprog/exception.h
- threads/vaddr.h
- threads/synch.c
- threads/synch.h
- devices/shutdown.c
- devices/shutdown.h
- devices/input.c
- devices/input.h
- filesys/filesys.h
- filesys/file.h
- filesys/file.c
- threads/interrupt.c
- threads/interrupt.h
- threads/intr-stubs.S
- threads/init.c

Do not modify referenced files unless the course requirement actually requires it.

In particular, do not redesign or modify the Pintos base file system implementation merely to implement file-related system calls.

For the additional system call assignment, modification/addition may also be required in:

- src/examples/additional.c
- src/examples/Makefile


## 4. Official Recommended Development Order

Follow this order unless there is a concrete technical reason not to.

### Stage 1 - Argument Passing

Goal:
Parse a command line containing multiple arguments and construct the initial user stack according to the 80x86 calling convention.

Example:

/bin/ls -l foo bar

must be parsed into:

- /bin/ls
- -l
- foo
- bar

Relevant flow:

threads/init.c
-> run_task()
-> process_execute()
-> thread_create()
-> start_process()
-> load()
-> setup_stack()
-> enter user program

Important:
- setup_stack() allocates the initial 4 KB stack page.
- The assignment requires constructing the argument stack after stack allocation.
- The complete command line must not be treated as the executable file name.
- The executable name must be separated from its arguments before filesys_open().
- Arguments must be pushed onto the user stack.
- Push argument strings.
- Apply required word alignment.
- Push argv[argc] = NULL.
- Push addresses of each argument.
- Push argv.
- Push argc.
- Push a fake return address.
- Arguments are assumed to fit within one 4 KB page.
- Course test programs use less than 128 bytes of arguments.

Useful debugging function:
- hex_dump()

Before implementing:
- inspect process_execute()
- inspect start_process()
- inspect load()
- inspect setup_stack()
- explain where the original complete command line exists and where parsing should occur.


## 5. Stage 2 - User Memory Access

System call arguments originate in user virtual memory and cannot be trusted.

Invalid user pointers include:

- NULL
- unmapped user virtual addresses
- addresses in kernel virtual memory
- pointers/ranges crossing invalid mappings

Invalid pointers must be rejected without damaging the kernel or another process.

Relevant helpers include:

- is_user_vaddr()
- is_kernel_vaddr()
- pagedir_get_page()

Preferred approach for this project:
explicitly validate user-provided addresses before dereferencing them unless the existing implementation clearly follows the alternative page-fault strategy.

The validation design must consider:

- scalar pointers
- C strings
- memory buffers
- buffers spanning page boundaries
- system call arguments read from the user stack

When an invalid access causes abnormal process termination, ensure the required exit behavior is preserved.

Do not merely check `ptr != NULL`.
Do not merely check the first byte of a multi-byte buffer if later bytes may cross into invalid memory.


## 6. Stage 3 - System Call Handler

Implement the system call dispatch mechanism in:

- userprog/syscall.c

Understand this flow first:

user program
-> lib/user/syscall.c
-> system call number and arguments placed on user stack
-> int $0x30
-> interrupt handling
-> syscall_handler(struct intr_frame *)
-> kernel implementation
-> result returned through eax

Important:

- `f->esp` points to the system call number on the user's stack.
- system call arguments follow it on the user stack.
- validate accesses to the user stack before dereferencing them.
- use system call numbers defined in syscall-nr.h.
- classify calls in syscall_handler(), for example using a switch.
- place syscall return values in `f->eax`.

Before implementation, inspect:

- lib/user/syscall.c
- lib/syscall-nr.h
- userprog/syscall.c
- threads/interrupt.h
- threads/interrupt.c


## 7. Stage 4 - Prj1-1 System Calls

Required Prj1-1 system calls include:

- halt
- exit
- exec
- wait
- read
- write

Also implement:

- fibonacci
- max_of_four_int

### halt

Terminate Pintos using the provided shutdown functionality.

Relevant helper:
- shutdown_power_off()


### exit

Terminate the current user process with the specified exit status.

Process termination must eventually cooperate with:

- thread_exit()
- process_exit()
- parent wait logic

The required process termination message must have the required course format.

Avoid duplicate exit messages.


### exec

Create/execute a child process using the Pintos process creation mechanism.

Important:
Pintos exec semantics for this assignment are not necessarily identical to UNIX exec.

Inspect:
- process_execute()

Correct synchronization between the parent and child may be necessary, especially around executable loading.


### wait

The parent must wait for a valid direct child to terminate and obtain the child's exit status.

Consider:

- whether the requested child PID is valid,
- whether it is a direct child,
- whether wait was already called for that child,
- how exit status is transferred,
- how parent and child lifetimes interact.

Synchronization will be needed.

Do not invent a process hierarchy mechanism before inspecting existing `struct thread` and process code.


### read - Prj1-1

At this stage, implement standard input behavior at minimum.

- STDIN = fd 0
- use input_getc() where appropriate


### write - Prj1-1

At this stage, implement standard output behavior at minimum.

- STDOUT = fd 1
- use putbuf() where appropriate


## 8. Additional System Calls

Implement exactly these names:

- int fibonacci(int n)
- int max_of_four_int(int a, int b, int c, int d)

Do not rename these APIs.

Required areas include:

- lib/syscall-nr.h
- lib/user/syscall.h
- lib/user/syscall.c
- userprog/syscall.h
- userprog/syscall.c

For `max_of_four_int`, a four-argument syscall wrapper is required on the user side.

Also provide the requested example user program:

- src/examples/additional.c

Executable name:
- additional

Expected usage:

./additional [num1] [num2] [num3] [num4]

It should print:

1. fibonacci(num1)
2. max_of_four_int(num1, num2, num3, num4)

Update src/examples/Makefile as required to build it.


## 9. Stage 5 - Prj1-2 File System Calls

Required file-related system calls:

- create
- remove
- open
- close
- filesize
- read
- write
- seek
- tell

At this stage, extend read/write beyond STDIN/STDOUT to ordinary files.

Use the existing Pintos file system APIs.

Inspect primarily:

- filesys/filesys.h
- filesys/file.h
- filesys/file.c

Do not redesign the file system.

The project does not require understanding or modifying the inode-level file system implementation.


## 10. File Descriptor Design

Each Pintos process/thread must independently manage its own file descriptors.

Reserved descriptors:

- 0 = STDIN
- 1 = STDOUT

Ordinary opened files should receive appropriate descriptors separate from these.

Before implementing, design and explain:

- where the per-process descriptor state is stored,
- what data structure is used,
- how an fd maps to `struct file *`,
- how descriptors are allocated,
- how invalid fds are rejected,
- how close() removes an fd,
- how all remaining open files are closed when a process exits.

Do not use one global file descriptor table shared by all processes.


## 11. File System Synchronization

The Pintos base file system does not provide internal synchronization.

Concurrent system calls may access the same file system state.

Therefore file-system access must be synchronized appropriately.

Relevant synchronization primitives are provided in:

- threads/synch.h
- threads/synch.c

Understand the critical section before adding synchronization.

Do not modify the underlying file system solely to add internal synchronization if synchronization can be provided at the syscall layer.

Avoid deadlock:
- acquire locks in a consistent manner,
- do not exit a process while unintentionally retaining a file system lock,
- validate user memory at an appropriate point so invalid pointers do not leave locks held.


## 12. Important Existing APIs

Useful APIs/functions to inspect include:

### User memory
- is_user_vaddr()
- is_kernel_vaddr()
- pagedir_get_page()

### Input/output
- input_getc()
- putbuf()

### Process
- process_execute()
- process_wait()
- process_exit()
- thread_exit()

### File system
- filesys_create()
- filesys_remove()
- filesys_open()
- file_length()
- file_read()
- file_write()
- file_seek()
- file_tell()
- file_close()

Do not assume exact signatures. Inspect the local repository before using them.


## 13. Testing Rules

Use the tests already provided with this Pintos distribution.

Primary grading commands from src/userprog:

make check

and when appropriate:

make grade

After a test run:

- inspect failing test names,
- inspect `.result`,
- inspect `.output`,
- inspect `.errors`,
- compare expected and actual behavior.

Do not change test code to make an implementation pass.

Tests include functionality, robustness, no-vm, and base file-system cases.

Pay special attention to robustness tests involving:

- invalid user pointers
- bad stack pointers
- pointers crossing page boundaries
- invalid file descriptors
- double close
- repeated wait
- missing executables
- resource cleanup


## 14. Development Procedure for Codex

Whenever the user says to start a stage, first perform only analysis unless they explicitly request immediate implementation.

Respond in this format:

### A. Relevant files
List files directly involved.

### B. Existing control flow
Trace the current function call path.

### C. Missing behavior
Explain exactly what the provided Pintos code does not implement.

### D. Data structure changes
Explain any fields or structures that would be added and why.

### E. Implementation plan
Give a small ordered plan.

### F. Risks/tests
List likely failure cases and relevant tests.

Only after the user asks to proceed with implementation:

1. make the minimal code changes,
2. show which files changed,
3. summarize each change,
4. build,
5. run relevant tests,
6. report failures without hiding them.


## 15. Scope Control

Do not:

- implement VM Project features,
- redesign Pintos scheduler unnecessarily,
- redesign the file system,
- perform broad cleanup/refactoring,
- modify unrelated tests,
- import a complete external Pintos solution,
- silently change assignment semantics,
- assume modern Linux semantics where this project's Pintos requirements differ.

If the local source and a generic Pintos implementation differ, prioritize:

1. this repository,
2. the course Project #1 requirements,
3. the course-provided tests,
4. the Pintos manual referenced by the course.


## 16. Current Work Strategy

Work on one stage at a time.

Recommended sequence:

1. Understand user-program execution flow
2. Argument Passing
3. User Memory Access
4. System Call Handler
5. exit / basic termination handling
6. exec / wait and parent-child synchronization
7. read/write for STDIN/STDOUT
8. halt and remaining Prj1-1 behavior
9. fibonacci / max_of_four_int
10. File Descriptor design
11. Prj1-2 file system calls
12. File System Synchronization
13. Full test suite
14. Cleanup and documentation review

Do not start the next stage merely because the current code compiles.
Check the relevant tests first.