#include "filesys/filesys.h"
#include "filesys/cache.h"
#include <debug.h>
#include <stdio.h>
#include <string.h>
#include "filesys/file.h"
#include "filesys/free-map.h"
#include "filesys/inode.h"
#include "filesys/directory.h"
#include "threads/thread.h"
#include "userprog/process.h"

/* Partition that contains the file system. */
struct block *fs_device;

static void do_format (void);

/* Initializes the file system module.
   If FORMAT is true, reformats the file system. */
void
filesys_init (bool format) 
{
  fs_device = block_get_role (BLOCK_FILESYS);
  if (fs_device == NULL)
    PANIC ("No file system device found, can't initialize file system.");

  cache_init ();
  inode_init ();
  free_map_init ();

  if (format) 
    do_format ();

  free_map_open ();
}

/* Shuts down the file system module, writing any unwritten data
   to disk. */
void
filesys_done (void) 
{
  if (fs_device == NULL)
    return;
  lock_acquire (&filesys_lock);
  free_map_close ();
  cache_flush_all ();
  lock_release (&filesys_lock);
}

static struct dir *
open_parent (const char *path, char name[NAME_MAX + 1], bool *trailing)
{
  struct dir *cwd = thread_current ()->cwd;
  struct dir *dir;

  if (*path == '\0')
    return NULL;
  dir = *path == '/' || cwd == NULL ? dir_open_root () : dir_reopen (cwd);
  while (*path == '/')
    path++;
  while (dir != NULL)
    {
      struct inode *inode;
      size_t len = strcspn (path, "/");

      if (len > NAME_MAX)
        {
          dir_close (dir);
          return NULL;
        }
      if (len == 0)
        {
          strlcpy (name, ".", NAME_MAX + 1);
          *trailing = true;
          return dir;
        }
      memcpy (name, path, len);
      name[len] = '\0';
      path += len;
      *trailing = *path == '/';
      while (*path == '/')
        path++;
      if (*path == '\0')
        return dir;
      dir_lookup (dir, name, &inode);
      dir_close (dir);
      dir = dir_open (inode);
    }
  return NULL;
}

static bool
create_entry (const char *path, off_t size, bool is_dir)
{
  char name[NAME_MAX + 1];
  bool trailing;
  struct dir *dir = open_parent (path, name, &trailing);
  block_sector_t sector;
  struct inode *inode = NULL;
  bool success = false;

  if (dir == NULL)
    return false;
  if ((is_dir || !trailing) && strcmp (name, ".") && strcmp (name, "..")
      && free_map_allocate (1, &sector))
    {
      if (is_dir)
        inode = dir_create (sector, 2, inode_get_inumber (dir_get_inode (dir)));
      else
        {
          inode = inode_create (sector, size, false);
          if (inode == NULL)
            free_map_release (sector, 1);
        }
      if (inode != NULL)
        {
          success = dir_add (dir, name, sector);
          if (!success)
            inode_remove (inode);
          inode_close (inode);
        }
    }
  dir_close (dir);
  return success;
}

/* Creates a file named NAME with the given INITIAL_SIZE.
   Returns true if successful, false otherwise.
   Fails if a file named NAME already exists,
   or if internal memory allocation fails. */
bool
filesys_create (const char *name, off_t initial_size) 
{
  return create_entry (name, initial_size, false);
}

bool
filesys_mkdir (const char *path)
{
  return create_entry (path, 0, true);
}

struct inode *
filesys_open_inode (const char *path)
{
  char name[NAME_MAX + 1];
  bool trailing;
  struct dir *dir = open_parent (path, name, &trailing);
  struct inode *inode = NULL;

  if (dir != NULL && dir_lookup (dir, name, &inode)
      && trailing && !inode_is_dir (inode))
    {
      inode_close (inode);
      inode = NULL;
    }
  dir_close (dir);
  return inode;
}

bool
filesys_chdir (const char *path)
{
  struct dir *dir = dir_open (filesys_open_inode (path));
  if (dir == NULL)
    return false;
  dir_close (thread_current ()->cwd);
  thread_current ()->cwd = dir;
  return true;
}

/* Opens the file with the given NAME.
   Returns the new file if successful or a null pointer
   otherwise.
   Fails if no file named NAME exists,
   or if an internal memory allocation fails. */
struct file *
filesys_open (const char *name)
{
  struct inode *inode = filesys_open_inode (name);

  if (inode != NULL && inode_is_dir (inode))
    {
      inode_close (inode);
      return NULL;
    }
  return file_open (inode);
}

/* Deletes the file named NAME.
   Returns true if successful, false on failure.
   Fails if no file named NAME exists,
   or if an internal memory allocation fails. */
bool
filesys_remove (const char *name) 
{
  char leaf[NAME_MAX + 1];
  bool trailing;
  struct dir *dir = open_parent (name, leaf, &trailing);
  bool success = dir != NULL && dir_remove (dir, leaf, trailing);
  dir_close (dir); 

  return success;
}

/* Formats the file system. */
static void
do_format (void)
{
  struct inode *root;

  printf ("Formatting file system...");
  free_map_create ();
  root = dir_create (ROOT_DIR_SECTOR, 16, ROOT_DIR_SECTOR);
  if (root == NULL)
    PANIC ("root directory creation failed");
  inode_close (root);
  free_map_close ();
  printf ("done.\n");
}
