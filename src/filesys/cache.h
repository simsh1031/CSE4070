#ifndef FILESYS_CACHE_H
#define FILESYS_CACHE_H

#include "devices/block.h"

void cache_init (void);
void cache_read (block_sector_t, void *, size_t offset, size_t size);
void cache_write (block_sector_t, const void *, size_t offset, size_t size);
void cache_invalidate (block_sector_t);
void cache_flush_all (void);

#endif
