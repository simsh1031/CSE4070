#ifndef VM_PAGE_H
#define VM_PAGE_H

#include <stdbool.h>
#include <stddef.h>
#include "filesys/off_t.h"

struct file;

void vm_init (void);
bool vm_space_init (void);
void vm_space_destroy (void);
bool vm_add_page (void *upage, bool writable, struct file *file,
                  off_t offset, size_t read_bytes);
bool vm_fault (const void *address, bool write, const void *esp);
int vm_mmap (struct file *file, void *address);

#endif
