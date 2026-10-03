#ifndef USERPROG_SYSCALL_H
#define USERPROG_SYSCALL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void syscall_init (void);

int fibonacci (int n);
int max_of_four_int (int a, int b, int c, int d);

bool user_address_valid (const void *uaddr);
bool user_range_valid (const void *uaddr, size_t size);
bool user_string_valid (const char *ustr);
bool copy_user_u32 (const void *uaddr, uint32_t *out);

#endif /* userprog/syscall.h */
