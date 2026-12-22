#ifndef VM_SWAP_H
#define VM_SWAP_H

#include <stddef.h>

#define SWAP_NONE ((size_t) -1)

void swap_init (void);
size_t swap_out (const void *page);
void swap_read (size_t slot, void *page);
void swap_free (size_t slot);

#endif
