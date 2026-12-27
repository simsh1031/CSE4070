#include "filesys/cache.h"
#include <debug.h>
#include <string.h>
#include "filesys/filesys.h"
#include "threads/synch.h"

#define CACHE_SIZE 64

struct cache_entry
  {
    bool valid;
    bool referenced;
    bool dirty;
    block_sector_t sector;
    uint8_t data[BLOCK_SECTOR_SIZE];
  };

static struct cache_entry cache[CACHE_SIZE];
static size_t hand;
static struct lock cache_lock;

void
cache_init (void)
{
  lock_init (&cache_lock);
  memset (cache, 0, sizeof cache);
  hand = 0;
}

static struct cache_entry *
lookup (block_sector_t sector)
{
  size_t i;

  for (i = 0; i < CACHE_SIZE; i++)
    if (cache[i].valid && cache[i].sector == sector)
      return &cache[i];
  return NULL;
}

static void
flush (struct cache_entry *entry)
{
  if (entry->valid && entry->dirty)
    {
      block_write (fs_device, entry->sector, entry->data);
      entry->dirty = false;
    }
}

static struct cache_entry *
select_victim (void)
{
  size_t i;

  for (i = 0; i < CACHE_SIZE; i++)
    if (!cache[i].valid)
      return &cache[i];

  for (;;)
    {
      struct cache_entry *entry = &cache[hand];
      hand = (hand + 1) % CACHE_SIZE;
      if (!entry->referenced)
        return entry;
      entry->referenced = false;
    }
}

static struct cache_entry *
get_entry (block_sector_t sector, bool overwrite)
{
  struct cache_entry *entry = lookup (sector);

  if (entry == NULL)
    {
      entry = select_victim ();
      flush (entry);
      if (!overwrite)
        block_read (fs_device, sector, entry->data);
      entry->sector = sector;
      entry->valid = true;
    }
  entry->referenced = true;
  return entry;
}

void
cache_read (block_sector_t sector, void *dst, size_t offset, size_t size)
{
  struct cache_entry *entry;

  ASSERT (offset <= BLOCK_SECTOR_SIZE && size <= BLOCK_SECTOR_SIZE - offset);
  lock_acquire (&cache_lock);
  entry = get_entry (sector, false);
  memcpy (dst, entry->data + offset, size);
  lock_release (&cache_lock);
}

void
cache_write (block_sector_t sector, const void *src, size_t offset, size_t size)
{
  struct cache_entry *entry;

  ASSERT (offset <= BLOCK_SECTOR_SIZE && size <= BLOCK_SECTOR_SIZE - offset);
  lock_acquire (&cache_lock);
  entry = get_entry (sector, size == BLOCK_SECTOR_SIZE);
  memcpy (entry->data + offset, src, size);
  entry->dirty = true;
  lock_release (&cache_lock);
}

void
cache_invalidate (block_sector_t sector)
{
  struct cache_entry *entry;

  lock_acquire (&cache_lock);
  entry = lookup (sector);
  if (entry != NULL)
    {
      entry->valid = false;
      entry->dirty = false;
    }
  lock_release (&cache_lock);
}

void
cache_flush_all (void)
{
  size_t i;

  lock_acquire (&cache_lock);
  for (i = 0; i < CACHE_SIZE; i++)
    flush (&cache[i]);
  lock_release (&cache_lock);
}
