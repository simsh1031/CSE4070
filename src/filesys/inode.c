#include "filesys/inode.h"
#include <list.h>
#include <debug.h>
#include <round.h>
#include "filesys/cache.h"
#include "filesys/filesys.h"
#include "filesys/free-map.h"
#include "threads/malloc.h"

/* Identifies an inode. */
#define INODE_MAGIC 0x494e4f44
#define DIRECT_CNT 123
#define INDIRECT_CNT (BLOCK_SECTOR_SIZE / sizeof (block_sector_t))
#define MAX_LENGTH ((DIRECT_CNT + INDIRECT_CNT + INDIRECT_CNT * INDIRECT_CNT) \
                    * BLOCK_SECTOR_SIZE)

/* On-disk inode.
   Must be exactly BLOCK_SECTOR_SIZE bytes long. */
struct inode_disk
  {
    block_sector_t direct[DIRECT_CNT];
    block_sector_t indirect;
    block_sector_t doubly_indirect;
    off_t length;                       /* File size in bytes. */
    unsigned magic;                     /* Magic number. */
    uint32_t is_dir;
  };

/* Returns the number of sectors to allocate for an inode SIZE
   bytes long. */
static inline size_t
bytes_to_sectors (off_t size)
{
  return DIV_ROUND_UP (size, BLOCK_SECTOR_SIZE);
}

/* In-memory inode. */
struct inode 
  {
    struct list_elem elem;              /* Element in inode list. */
    block_sector_t sector;              /* Sector number of disk location. */
    int open_cnt;                       /* Number of openers. */
    bool removed;                       /* True if deleted, false otherwise. */
    int deny_write_cnt;                 /* 0: writes ok, >0: deny writes. */
    struct inode_disk data;             /* Inode content. */
  };

enum block_action
  {
    LOOKUP,
    ALLOCATE,
    RELEASE
  };

static block_sector_t
access_block (block_sector_t *sector, size_t index, int depth,
              enum block_action action)
{
  static const uint8_t zeros[BLOCK_SECTOR_SIZE];
  block_sector_t result;
  bool allocated = false;

  if (*sector == 0)
    {
      if (action != ALLOCATE || !free_map_allocate (1, sector))
        return 0;
      cache_write (*sector, zeros, 0, sizeof zeros);
      allocated = true;
    }

  if (depth == 0)
    result = *sector;
  else
    {
      size_t span = depth == 2 ? INDIRECT_CNT : 1;
      size_t offset = index / span * sizeof (block_sector_t);
      block_sector_t child, old;

      cache_read (*sector, &child, offset, sizeof child);
      old = child;
      result = access_block (&child, index % span, depth - 1, action);
      if (child != old)
        cache_write (*sector, &child, offset, sizeof child);
    }

  if ((action == RELEASE && index == 0) || (allocated && result == 0))
    {
      free_map_release (*sector, 1);
      *sector = 0;
    }
  return result;
}

static block_sector_t
inode_block (struct inode_disk *data, size_t index, enum block_action action)
{
  if (index < DIRECT_CNT)
    return access_block (&data->direct[index], 0, 0, action);
  index -= DIRECT_CNT;
  if (index < INDIRECT_CNT)
    return access_block (&data->indirect, index, 1, action);
  return access_block (&data->doubly_indirect, index - INDIRECT_CNT, 2,
                       action);
}

static void
release_blocks (struct inode_disk *data, size_t count, size_t keep)
{
  while (count > keep)
    inode_block (data, --count, RELEASE);
}

static bool
inode_grow (struct inode *inode, off_t length)
{
  size_t old = bytes_to_sectors (inode->data.length);
  size_t i;

  if (length < 0 || (size_t) length > MAX_LENGTH
      || bytes_to_sectors (length) > block_size (fs_device))
    return false;
  for (i = old; i < bytes_to_sectors (length); i++)
    if (inode_block (&inode->data, i, ALLOCATE) == 0)
      {
        release_blocks (&inode->data, i, old);
        return false;
      }
  inode->data.length = length;
  cache_write (inode->sector, &inode->data, 0, sizeof inode->data);
  return true;
}

/* Returns the block device sector that contains byte offset POS
   within INODE.
   Returns -1 if INODE does not contain data for a byte at offset
   POS. */
static block_sector_t
byte_to_sector (struct inode *inode, off_t pos)
{
  ASSERT (inode != NULL);
  if (pos >= 0 && pos < inode->data.length)
    return inode_block (&inode->data, pos / BLOCK_SECTOR_SIZE, LOOKUP);
  else
    return -1;
}

/* List of open inodes, so that opening a single inode twice
   returns the same `struct inode'. */
static struct list open_inodes;

/* Initializes the inode module. */
void
inode_init (void) 
{
  list_init (&open_inodes);
}

/* Initializes an inode with LENGTH bytes of data and
   writes the new inode to sector SECTOR on the file system
   device. */
struct inode *
inode_create (block_sector_t sector, off_t length, bool is_dir)
{
  struct inode *inode;

  /* If this assertion fails, the inode structure is not exactly
     one sector in size, and you should fix that. */
  ASSERT (sizeof (struct inode_disk) == BLOCK_SECTOR_SIZE);

  inode = calloc (1, sizeof *inode);
  if (inode == NULL)
    return NULL;
  inode->sector = sector;
  inode->open_cnt = 1;
  inode->data.magic = INODE_MAGIC;
  inode->data.is_dir = is_dir;
  if (!inode_grow (inode, length))
    {
      free (inode);
      return NULL;
    }
  list_push_front (&open_inodes, &inode->elem);
  return inode;
}

/* Reads an inode from SECTOR
   and returns a `struct inode' that contains it.
   Returns a null pointer if memory allocation fails. */
struct inode *
inode_open (block_sector_t sector)
{
  struct list_elem *e;
  struct inode *inode;

  /* Check whether this inode is already open. */
  for (e = list_begin (&open_inodes); e != list_end (&open_inodes);
       e = list_next (e)) 
    {
      inode = list_entry (e, struct inode, elem);
      if (inode->sector == sector) 
        {
          inode_reopen (inode);
          return inode; 
        }
    }

  /* Allocate memory. */
  inode = malloc (sizeof *inode);
  if (inode == NULL)
    return NULL;

  /* Initialize. */
  list_push_front (&open_inodes, &inode->elem);
  inode->sector = sector;
  inode->open_cnt = 1;
  inode->deny_write_cnt = 0;
  inode->removed = false;
  cache_read (sector, &inode->data, 0, sizeof inode->data);
  return inode;
}

/* Reopens and returns INODE. */
struct inode *
inode_reopen (struct inode *inode)
{
  if (inode != NULL)
    inode->open_cnt++;
  return inode;
}

/* Returns INODE's inode number. */
block_sector_t
inode_get_inumber (const struct inode *inode)
{
  return inode->sector;
}

/* Closes INODE and writes it to disk.
   If this was the last reference to INODE, frees its memory.
   If INODE was also a removed inode, frees its blocks. */
void
inode_close (struct inode *inode) 
{
  /* Ignore null pointer. */
  if (inode == NULL)
    return;

  /* Release resources if this was the last opener. */
  if (--inode->open_cnt == 0)
    {
      /* Remove from inode list and release lock. */
      list_remove (&inode->elem);
 
      /* Deallocate blocks if removed. */
      if (inode->removed) 
        {
          release_blocks (&inode->data, bytes_to_sectors (inode->data.length), 0);
          free_map_release (inode->sector, 1);
        }

      free (inode); 
    }
}

/* Marks INODE to be deleted when it is closed by the last caller who
   has it open. */
void
inode_remove (struct inode *inode) 
{
  ASSERT (inode != NULL);
  inode->removed = true;
}

/* Reads SIZE bytes from INODE into BUFFER, starting at position OFFSET.
   Returns the number of bytes actually read, which may be less
   than SIZE if an error occurs or end of file is reached. */
off_t
inode_read_at (struct inode *inode, void *buffer_, off_t size, off_t offset) 
{
  uint8_t *buffer = buffer_;
  off_t bytes_read = 0;

  while (size > 0 && offset >= 0)
    {
      /* Disk sector to read, starting byte offset within sector. */
      block_sector_t sector_idx = byte_to_sector (inode, offset);
      int sector_ofs = offset % BLOCK_SECTOR_SIZE;

      /* Bytes left in inode, bytes left in sector, lesser of the two. */
      off_t inode_left = inode_length (inode) - offset;
      int sector_left = BLOCK_SECTOR_SIZE - sector_ofs;
      int min_left = inode_left < sector_left ? inode_left : sector_left;

      /* Number of bytes to actually copy out of this sector. */
      int chunk_size = size < min_left ? size : min_left;
      if (chunk_size <= 0)
        break;

      if (sector_idx == 0)
        break;
      cache_read (sector_idx, buffer + bytes_read, sector_ofs, chunk_size);

      /* Advance. */
      size -= chunk_size;
      offset += chunk_size;
      bytes_read += chunk_size;
    }

  return bytes_read;
}

/* Writes SIZE bytes from BUFFER into INODE, starting at OFFSET.
   Returns the number of bytes actually written, which may be
   less than SIZE if end of file is reached or an error occurs. */
off_t
inode_write_at (struct inode *inode, const void *buffer_, off_t size,
                off_t offset) 
{
  const uint8_t *buffer = buffer_;
  off_t bytes_written = 0;

  if (inode->deny_write_cnt || offset < 0 || size <= 0
      || (size_t) offset > MAX_LENGTH || (size_t) size > MAX_LENGTH - offset)
    return 0;
  if (offset + size > inode->data.length && !inode_grow (inode, offset + size))
    return 0;

  while (size > 0) 
    {
      /* Sector to write, starting byte offset within sector. */
      block_sector_t sector_idx = byte_to_sector (inode, offset);
      int sector_ofs = offset % BLOCK_SECTOR_SIZE;

      /* Bytes left in inode, bytes left in sector, lesser of the two. */
      off_t inode_left = inode_length (inode) - offset;
      int sector_left = BLOCK_SECTOR_SIZE - sector_ofs;
      int min_left = inode_left < sector_left ? inode_left : sector_left;

      /* Number of bytes to actually write into this sector. */
      int chunk_size = size < min_left ? size : min_left;
      if (chunk_size <= 0)
        break;

      if (sector_idx == 0)
        break;
      cache_write (sector_idx, buffer + bytes_written, sector_ofs, chunk_size);

      /* Advance. */
      size -= chunk_size;
      offset += chunk_size;
      bytes_written += chunk_size;
    }

  return bytes_written;
}

/* Disables writes to INODE.
   May be called at most once per inode opener. */
void
inode_deny_write (struct inode *inode) 
{
  inode->deny_write_cnt++;
  ASSERT (inode->deny_write_cnt <= inode->open_cnt);
}

/* Re-enables writes to INODE.
   Must be called once by each inode opener who has called
   inode_deny_write() on the inode, before closing the inode. */
void
inode_allow_write (struct inode *inode) 
{
  ASSERT (inode->deny_write_cnt > 0);
  ASSERT (inode->deny_write_cnt <= inode->open_cnt);
  inode->deny_write_cnt--;
}

/* Returns the length, in bytes, of INODE's data. */
off_t
inode_length (const struct inode *inode)
{
  return inode->data.length;
}

bool
inode_is_dir (const struct inode *inode)
{
  return inode->data.is_dir;
}

bool
inode_has_other_openers (const struct inode *inode)
{
  return inode->open_cnt > 1;
}
