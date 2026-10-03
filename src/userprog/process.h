#ifndef USERPROG_PROCESS_H
#define USERPROG_PROCESS_H

#include "threads/thread.h"

struct file;
struct lock;

extern struct lock filesys_lock;

tid_t process_execute (const char *file_name);
int process_wait (tid_t);
void process_terminate (int status) NO_RETURN;
void process_exit (void);
void process_activate (void);

int process_fd_install (struct file *);
struct file *process_fd_lookup (int fd);

bool process_fd_close (int fd);
void process_fd_close_all (void);

#endif /* userprog/process.h */
