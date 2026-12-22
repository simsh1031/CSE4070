#include "vm/page.h"
#include <hash.h>
#include <limits.h>
#include <string.h>
#include "filesys/file.h"
#include "threads/malloc.h"
#include "threads/palloc.h"
#include "threads/synch.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#include "userprog/pagedir.h"
#include "userprog/process.h"
#include "vm/swap.h"

#define STACK_LIMIT (8 * 1024 * 1024)

struct vm_space
  {
    struct hash pages;
    uint8_t *stack_bottom;
    struct list mapped_files;
    int next_mapid;
  };

struct mapped_file
  {
    struct file *file;
    struct list_elem elem;
  };

struct vm_page
  {
    void *upage;
    void *kpage;
    bool writable;
    bool mapped;
    struct thread *owner;
    struct file *file;
    off_t offset;
    size_t read_bytes;
    size_t slot;
    struct hash_elem elem;
    struct list_elem frame_elem;
  };

static struct lock vm_lock;
static struct list frames;
static void destroy_page (struct hash_elem *, void *);

static unsigned
page_hash (const struct hash_elem *e, void *aux UNUSED)
{
  const struct vm_page *page = hash_entry (e, struct vm_page, elem);
  return hash_bytes (&page->upage, sizeof page->upage);
}

static bool
page_less (const struct hash_elem *a, const struct hash_elem *b,
           void *aux UNUSED)
{
  return hash_entry (a, struct vm_page, elem)->upage
         < hash_entry (b, struct vm_page, elem)->upage;
}

static struct vm_page *
find_page (const void *address)
{
  struct vm_page key;
  struct hash_elem *e;

  key.upage = pg_round_down (address);
  e = hash_find (&thread_current ()->vm->pages, &key.elem);
  return e == NULL ? NULL : hash_entry (e, struct vm_page, elem);
}

static bool
add_page (void *upage, bool writable, struct file *file,
          off_t offset, size_t read_bytes)
{
  struct vm_page *page = malloc (sizeof *page);

  if (page == NULL)
    return false;
  page->upage = upage;
  page->kpage = NULL;
  page->writable = writable;
  page->mapped = false;
  page->owner = thread_current ();
  page->file = file;
  page->offset = offset;
  page->read_bytes = read_bytes;
  page->slot = SWAP_NONE;
  if (hash_insert (&page->owner->vm->pages, &page->elem) != NULL)
    {
      free (page);
      return false;
    }
  return true;
}

void
vm_init (void)
{
  lock_init (&vm_lock);
  list_init (&frames);
  swap_init ();
}

bool
vm_space_init (void)
{
  struct vm_space *space = malloc (sizeof *space);

  if (space == NULL)
    return false;
  if (!hash_init (&space->pages, page_hash, page_less, NULL))
    {
      free (space);
      return false;
    }
  space->stack_bottom = PHYS_BASE;
  list_init (&space->mapped_files);
  space->next_mapid = 1;
  thread_current ()->vm = space;
  return true;
}

bool
vm_add_page (void *upage, bool writable, struct file *file,
             off_t offset, size_t read_bytes)
{
  bool success;

  ASSERT (pg_ofs (upage) == 0 && read_bytes <= PGSIZE);
  lock_acquire (&vm_lock);
  success = add_page (upage, writable, file, offset, read_bytes);
  lock_release (&vm_lock);
  return success;
}

static bool
write_back (struct vm_page *page)
{
  if (!page->mapped || page->kpage == NULL
      || !pagedir_is_dirty (page->owner->pagedir, page->upage))
    return true;
  return file_write_at (page->file, page->kpage, page->read_bytes,
                        page->offset) == (int) page->read_bytes;
}

static void *
get_frame (void)
{
  void *kpage = palloc_get_page (PAL_USER);

  if (kpage != NULL)
    return kpage;
  while (!list_empty (&frames))
    {
      struct vm_page *page = list_entry (list_front (&frames),
                                         struct vm_page, frame_elem);
      uint32_t *pd = page->owner->pagedir;
      bool saved;

      if (pagedir_is_accessed (pd, page->upage))
        {
          pagedir_set_accessed (pd, page->upage, false);
          list_push_back (&frames, list_pop_front (&frames));
          continue;
        }

      // 디스크 쓰기 중 소유자가 페이지를 변경하지 못하게 한다.
      pagedir_clear_page (pd, page->upage);
      if (page->mapped)
        saved = write_back (page);
      else
        {
          page->slot = swap_out (page->kpage);
          saved = page->slot != SWAP_NONE;
        }
      if (!saved)
        {
          bool restored = pagedir_set_page (pd, page->upage, page->kpage,
                                             page->writable);
          ASSERT (restored);
          pagedir_set_dirty (pd, page->upage, true);
          return NULL;
        }
      kpage = page->kpage;
      page->kpage = NULL;
      list_remove (&page->frame_elem);
      return kpage;
    }
  return NULL;
}

static bool
claim_page (struct vm_page *page)
{
  uint8_t *kpage;

  if (page->kpage != NULL)
    return true;
  kpage = get_frame ();
  if (kpage == NULL)
    return false;
  if (page->slot != SWAP_NONE)
    swap_read (page->slot, kpage);
  else
    {
      if (page->read_bytes > 0
          && file_read_at (page->file, kpage, page->read_bytes, page->offset)
             != (int) page->read_bytes)
        {
          palloc_free_page (kpage);
          return false;
        }
      memset (kpage + page->read_bytes, 0, PGSIZE - page->read_bytes);
    }
  if (!pagedir_set_page (page->owner->pagedir, page->upage, kpage,
                         page->writable))
    {
      palloc_free_page (kpage);
      return false;
    }
  if (page->slot != SWAP_NONE)
    {
      swap_free (page->slot);
      page->slot = SWAP_NONE;
    }
  page->kpage = kpage;
  list_push_back (&frames, &page->frame_elem);
  return true;
}

bool
vm_fault (const void *address, bool write, const void *esp)
{
  struct thread *cur = thread_current ();
  struct vm_page *page;
  bool success = false;
  bool held;

  if (address == NULL || !is_user_vaddr (address) || cur->vm == NULL)
    return false;

  // FS -> VM 순서를 유지하며, FS I/O 중의 fault는 기존 lock을 재사용한다.
  held = lock_held_by_current_thread (&filesys_lock);
  if (!held)
    lock_acquire (&filesys_lock);
  lock_acquire (&vm_lock);
  page = find_page (address);
  if (page == NULL)
    {
      uint8_t *bottom = pg_round_down (address);
      uintptr_t sp = (uintptr_t) esp;

      if (sp < (uintptr_t) PHYS_BASE - STACK_LIMIT
          || sp > (uintptr_t) PHYS_BASE
          || (uintptr_t) address < sp - 32
          || bottom < (uint8_t *) PHYS_BASE - STACK_LIMIT)
        goto done;
      while (cur->vm->stack_bottom > bottom)
        {
          uint8_t *next = cur->vm->stack_bottom - PGSIZE;
          if (!add_page (next, true, NULL, 0, 0))
            goto done;
          cur->vm->stack_bottom = next;
        }
      page = find_page (address);
    }
  if (page != NULL && (!write || page->writable))
    success = claim_page (page);

 done:
  lock_release (&vm_lock);
  if (!held)
    lock_release (&filesys_lock);
  return success;
}

int
vm_mmap (struct file *file, void *address)
{
  struct vm_space *space = thread_current ()->vm;
  struct mapped_file *mapping;
  off_t length;
  size_t i, count;
  int id = -1;

  if (space == NULL || address == NULL || !is_user_vaddr (address)
      || pg_ofs (address) != 0 || space->next_mapid == INT_MAX)
    return -1;
  lock_acquire (&filesys_lock);
  lock_acquire (&vm_lock);
  length = file_length (file);
  if (length <= 0 || (size_t) length > (uintptr_t) PHYS_BASE
                                      - (uintptr_t) address)
    goto done;
  count = ((size_t) length + PGSIZE - 1) / PGSIZE;
  for (i = 0; i < count; i++)
    if (find_page ((uint8_t *) address + i * PGSIZE) != NULL)
      goto done;

  mapping = malloc (sizeof *mapping);
  if (mapping == NULL)
    goto done;
  mapping->file = file_reopen (file);
  if (mapping->file == NULL)
    {
      free (mapping);
      goto done;
    }
  for (i = 0; i < count; i++)
    {
      void *upage = (uint8_t *) address + i * PGSIZE;
      size_t bytes = length < PGSIZE ? length : PGSIZE;

      if (!add_page (upage, true, mapping->file, i * PGSIZE, bytes))
        {
          while (i > 0)
            {
              struct vm_page *page;
              i--;
              page = find_page ((uint8_t *) address + i * PGSIZE);
              hash_delete (&space->pages, &page->elem);
              destroy_page (&page->elem, NULL);
            }
          file_close (mapping->file);
          free (mapping);
          goto done;
        }
      find_page (upage)->mapped = true;
      length -= bytes;
    }
  id = space->next_mapid++;
  list_push_back (&space->mapped_files, &mapping->elem);

 done:
  lock_release (&vm_lock);
  lock_release (&filesys_lock);
  return id;
}

static void
destroy_page (struct hash_elem *e, void *aux UNUSED)
{
  struct vm_page *page = hash_entry (e, struct vm_page, elem);

  if (page->kpage != NULL)
    {
      pagedir_clear_page (page->owner->pagedir, page->upage);
      if (!write_back (page))
        page->owner->exit_status = -1;
      list_remove (&page->frame_elem);
      palloc_free_page (page->kpage);
    }
  if (page->slot != SWAP_NONE)
    swap_free (page->slot);
  free (page);
}

void
vm_space_destroy (void)
{
  struct thread *cur = thread_current ();

  if (cur->vm == NULL)
    return;
  lock_acquire (&filesys_lock);
  lock_acquire (&vm_lock);
  hash_destroy (&cur->vm->pages, destroy_page);
  while (!list_empty (&cur->vm->mapped_files))
    {
      struct mapped_file *mapping = list_entry (
          list_pop_front (&cur->vm->mapped_files), struct mapped_file, elem);
      file_close (mapping->file);
      free (mapping);
    }
  free (cur->vm);
  cur->vm = NULL;
  lock_release (&vm_lock);
  lock_release (&filesys_lock);
}
