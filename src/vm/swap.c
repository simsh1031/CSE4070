#include "vm/swap.h"
#include <bitmap.h>
#include <debug.h>
#include <stdint.h>
#include "devices/block.h"
#include "threads/vaddr.h"

#define SECTORS_PER_PAGE (PGSIZE / BLOCK_SECTOR_SIZE)

static struct block *swap_device;
static struct bitmap *slots;

void
swap_init (void)
{
  swap_device = block_get_role (BLOCK_SWAP);
  if (swap_device != NULL)
    {
      slots = bitmap_create (block_size (swap_device) / SECTORS_PER_PAGE);
      if (slots == NULL)
        PANIC ("Cannot allocate swap bitmap");
    }
}

// 슬롯과 디스크 접근은 호출자의 VM lock으로 보호한다.
size_t
swap_out (const void *page)
{
  size_t slot;
  size_t i;

  if (slots == NULL)
    return SWAP_NONE;
  slot = bitmap_scan_and_flip (slots, 0, 1, false);
  if (slot == BITMAP_ERROR)
    return SWAP_NONE;
  for (i = 0; i < SECTORS_PER_PAGE; i++)
    block_write (swap_device, slot * SECTORS_PER_PAGE + i,
                 (const uint8_t *) page + i * BLOCK_SECTOR_SIZE);
  return slot;
}

void
swap_read (size_t slot, void *page)
{
  size_t i;

  ASSERT (slots != NULL && bitmap_test (slots, slot));
  for (i = 0; i < SECTORS_PER_PAGE; i++)
    block_read (swap_device, slot * SECTORS_PER_PAGE + i,
                (uint8_t *) page + i * BLOCK_SECTOR_SIZE);
}

void
swap_free (size_t slot)
{
  ASSERT (slots != NULL && bitmap_test (slots, slot));
  bitmap_reset (slots, slot);
}
