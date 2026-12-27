#include "userprog/syscall.h"
#include <stdio.h>
#include <limits.h>
#include <string.h>
#include <syscall-nr.h>
#include "devices/input.h"
#include "devices/shutdown.h"
#include "filesys/directory.h"
#include "filesys/file.h"
#include "filesys/filesys.h"
#include "filesys/inode.h"
#include "threads/interrupt.h"
#include "threads/malloc.h"
#include "threads/synch.h"
#include "threads/pte.h"
#include "threads/thread.h"
#include "userprog/pagedir.h"
#include "userprog/process.h"
#ifdef VM
#include "vm/page.h"
#endif

static void syscall_handler (struct intr_frame *);
static bool check_buffer (const void *, size_t, bool);
static bool check_string (const char *);
static void syscall_exit (int status) NO_RETURN;
#ifdef VM
static int syscall_io (struct file *, void *, unsigned, bool);
#endif

struct fd_entry
  {
    int fd;
    struct file *file;
    struct dir *dir;
    struct list_elem elem;
  };

static struct fd_entry *find_fd (int fd);
static int open_fd (const char *);
static void close_file (struct fd_entry *entry);

void
syscall_init (void) 
{
  process_init ();
  intr_register_int (0x30, 3, INTR_ON, syscall_handler, "syscall");
}

static void
syscall_handler (struct intr_frame *f)
{
  uint32_t number;
  uint32_t args[4];
  size_t argc;
  uintptr_t esp = (uintptr_t) f->esp;
  struct fd_entry *entry;

#ifdef VM
  struct thread *cur = thread_current ();
  cur->user_esp = f->esp;
#endif
  if (!check_buffer (f->esp, sizeof number, false))
    goto invalid;
  memcpy (&number, f->esp, sizeof number);

  switch (number)
    {
    case SYS_HALT:
      argc = 0;
      break;
    case SYS_EXIT:
    case SYS_EXEC:
    case SYS_WAIT:
    case SYS_FIBONACCI:
    case SYS_REMOVE:
    case SYS_OPEN:
    case SYS_CLOSE:
    case SYS_FILESIZE:
    case SYS_TELL:
    case SYS_CHDIR:
    case SYS_MKDIR:
    case SYS_ISDIR:
    case SYS_INUMBER:
      argc = 1;
      break;
    case SYS_CREATE:
    case SYS_READDIR:
    case SYS_SEEK:
#ifdef VM
    case SYS_MMAP:
#endif
      argc = 2;
      break;
    case SYS_READ:
    case SYS_WRITE:
      argc = 3;
      break;
    case SYS_MAX_OF_FOUR_INT:
      argc = 4;
      break;
    default:
      goto invalid;
    }

  if (argc > 0)
    {
      const void *user_args = (const void *) (esp + sizeof number);
      if (!check_buffer (user_args, argc * sizeof *args, false))
        goto invalid;
      memcpy (args, user_args, argc * sizeof *args);
    }

  switch (number)
    {
#ifdef VM
    case SYS_MMAP:
      entry = find_fd ((int) args[0]);
      f->eax = entry == NULL || entry->dir != NULL
               ? -1 : vm_mmap (entry->file, (void *) args[1]);
      break;
#endif
    case SYS_CREATE:
    case SYS_REMOVE:
    case SYS_OPEN:
    case SYS_CHDIR:
    case SYS_MKDIR:
      {
        const char *user_name = (const char *) args[0];
        char *name;
        size_t length;

        if (!check_string (user_name))
          goto invalid;
        f->eax = number == SYS_OPEN ? -1 : 0;
        if (number == SYS_CREATE && args[1] > INT_MAX)
          break;
        length = strlen (user_name) + 1;
        name = malloc (length);
        if (name == NULL)
          break;
        strlcpy (name, user_name, length);
        lock_acquire (&filesys_lock);
        if (number == SYS_OPEN)
          f->eax = open_fd (name);
        else if (number == SYS_CREATE)
          f->eax = filesys_create (name, args[1]);
        else if (number == SYS_MKDIR)
          f->eax = filesys_mkdir (name);
        else if (number == SYS_CHDIR)
          f->eax = filesys_chdir (name);
        else
          f->eax = filesys_remove (name);
        lock_release (&filesys_lock);
        free (name);
        break;
      }
    case SYS_READDIR:
      {
        char name[NAME_MAX + 1];
        if (!check_buffer ((void *) args[1], sizeof name, true))
          goto invalid;
        entry = find_fd ((int) args[0]);
        f->eax = false;
        if (entry == NULL || entry->dir == NULL)
          break;
        lock_acquire (&filesys_lock);
        f->eax = dir_readdir (entry->dir, name);
        lock_release (&filesys_lock);
        if (f->eax)
          strlcpy ((char *) args[1], name, sizeof name);
        break;
      }
    case SYS_ISDIR:
      entry = find_fd ((int) args[0]);
      f->eax = entry != NULL && entry->dir != NULL;
      break;
    case SYS_INUMBER:
      entry = find_fd ((int) args[0]);
      f->eax = -1;
      if (entry != NULL)
        {
          struct inode *inode = entry->dir != NULL
                                ? dir_get_inode (entry->dir)
                                : file_get_inode (entry->file);
          f->eax = inode_get_inumber (inode);
        }
      break;
    case SYS_CLOSE:
      entry = find_fd ((int) args[0]);
      if (entry != NULL)
        close_file (entry);
      break;
    case SYS_FILESIZE:
    case SYS_SEEK:
    case SYS_TELL:
      entry = find_fd ((int) args[0]);
      f->eax = -1;
      if (entry == NULL || entry->dir != NULL)
        break;
      if (number == SYS_SEEK && args[1] > INT_MAX)
        goto invalid;
      lock_acquire (&filesys_lock);
      if (number == SYS_FILESIZE)
        f->eax = file_length (entry->file);
      else if (number == SYS_TELL)
        f->eax = file_tell (entry->file);
      else
        file_seek (entry->file, args[1]);
      lock_release (&filesys_lock);
      break;
    case SYS_FIBONACCI:
      f->eax = fibonacci ((int) args[0]);
      break;
    case SYS_MAX_OF_FOUR_INT:
      f->eax = max_of_four_int ((int) args[0], (int) args[1],
                                (int) args[2], (int) args[3]);
      break;
    case SYS_HALT:
      shutdown_power_off ();
    case SYS_EXIT:
      syscall_exit ((int) args[0]);
    case SYS_EXEC:
      if (!check_string ((const char *) args[0]))
        goto invalid;
      // process_execute가 자식 생성 전에 명령행을 커널 페이지로 복사함
      f->eax = process_execute ((const char *) args[0]);
      break;
    case SYS_WAIT:
      f->eax = process_wait ((tid_t) args[0]);
      break;
    case SYS_READ:
    case SYS_WRITE:
      if (!check_buffer ((const void *) args[1], args[2],
                         number == SYS_READ))
        goto invalid;
      if (number == SYS_READ && (int) args[0] == 0)
        {
#ifdef VM
          f->eax = syscall_io (NULL, (void *) args[1], args[2], false);
#else
          uint8_t *buffer = (uint8_t *) args[1];
          unsigned i;
          for (i = 0; i < args[2]; i++)
            buffer[i] = input_getc ();
          f->eax = args[2];
#endif
        }
      else if (number == SYS_WRITE && (int) args[0] == 1)
        {
#ifdef VM
          f->eax = syscall_io (NULL, (void *) args[1], args[2], true);
#else
          if (args[2] > 0)
            putbuf ((const char *) args[1], args[2]);
          f->eax = args[2];
#endif
        }
      else
        {
          entry = find_fd ((int) args[0]);
          f->eax = -1;
          if (entry == NULL || entry->dir != NULL || args[2] > INT_MAX)
            break;
#ifdef VM
          f->eax = syscall_io (entry->file, (void *) args[1], args[2],
                               number == SYS_WRITE);
#else
          lock_acquire (&filesys_lock);
          f->eax = number == SYS_READ
                   ? file_read (entry->file, (void *) args[1], args[2])
                   : file_write (entry->file, (const void *) args[1], args[2]);
          lock_release (&filesys_lock);
#endif
        }
      break;
    }
#ifdef VM
  cur->user_esp = NULL;
#endif
  return;

 invalid:
  syscall_exit (-1);
}

#ifdef VM
// 사용자 페이지 fault가 디스크나 콘솔 lock 안에서 발생하지 않게 한다.
static int
syscall_io (struct file *file, void *buffer, unsigned size, bool write)
{
  uint8_t bounce[512];
  unsigned done = 0;

  while (done < size)
    {
      unsigned chunk = size - done < sizeof bounce
                       ? size - done : sizeof bounce;
      int count;

      if (write)
        memcpy (bounce, (uint8_t *) buffer + done, chunk);
      if (file != NULL)
        {
          lock_acquire (&filesys_lock);
          count = write ? file_write (file, bounce, chunk)
                        : file_read (file, bounce, chunk);
          lock_release (&filesys_lock);
        }
      else
        {
          unsigned i;
          if (write)
            putbuf ((const char *) bounce, chunk);
          else
            for (i = 0; i < chunk; i++)
              bounce[i] = input_getc ();
          count = chunk;
        }
      if (count <= 0)
        break;
      if (!write)
        memcpy ((uint8_t *) buffer + done, bounce, count);
      done += count;
      if ((unsigned) count < chunk)
        break;
    }
  return done;
}
#endif

// FD 목록은 현재 프로세스만 접근하므로 FS lock 없이 조회함
static struct fd_entry *
find_fd (int fd)
{
  struct list *files = &thread_current ()->open_files;
  struct list_elem *e;

  for (e = list_begin (files); e != list_end (files); e = list_next (e))
    {
      struct fd_entry *entry = list_entry (e, struct fd_entry, elem);
      if (entry->fd == fd)
        return entry;
    }
  return NULL;
}

static int
open_fd (const char *name)
{
  struct thread *cur = thread_current ();
  struct fd_entry *entry;
  struct inode *inode;

  if (cur->next_fd == INT_MAX)
    return -1;
  entry = calloc (1, sizeof *entry);
  if (entry == NULL)
    return -1;
  inode = filesys_open_inode (name);
  if (inode != NULL && inode_is_dir (inode))
    entry->dir = dir_open (inode);
  else if (inode != NULL)
    entry->file = file_open (inode);
  if (entry->file == NULL && entry->dir == NULL)
    {
      free (entry);
      return -1;
    }
  entry->fd = cur->next_fd++;
  list_push_back (&cur->open_files, &entry->elem);
  return entry->fd;
}

// 호출자는 FS lock을 보유하지 않음
static void
close_file (struct fd_entry *entry)
{
  list_remove (&entry->elem);
  lock_acquire (&filesys_lock);
  if (entry->dir != NULL)
    dir_close (entry->dir);
  else
    file_close (entry->file);
  lock_release (&filesys_lock);
  free (entry);
}

// 정상 종료와 사용자 예외 종료가 같은 경로에서 파일을 회수함
void
syscall_close_files (void)
{
  struct list *files = &thread_current ()->open_files;

  while (!list_empty (files))
    close_file (list_entry (list_front (files), struct fd_entry, elem));
}

static void
syscall_exit (int status)
{
  thread_current ()->exit_status = status;
  thread_exit ();
}

// 시작 주소만 검사하면 페이지 경계에 걸친 인자를 놓칠 수 있음
static bool
check_buffer (const void *buffer, size_t size, bool write)
{
  uint32_t *pd = thread_current ()->pagedir;
  uintptr_t addr = (uintptr_t) buffer;
#ifndef VM
  uint32_t flags = PTE_P | PTE_U | (write ? PTE_W : 0);
#endif

  if (size == 0)
    return true;
  if (buffer == NULL || !is_user_vaddr (buffer) || pd == NULL
      || size > (uintptr_t) PHYS_BASE - addr)
    return false;

  while (size > 0)
    {
      const void *page = (const void *) addr;
      size_t chunk = PGSIZE - pg_ofs (page);

#ifdef VM
      if (!vm_fault (page, write, thread_current ()->user_esp))
        return false;
#else
      uint32_t pde = pd[pd_no (page)];
      uint32_t *pt;
      if ((pde & flags) != flags)
        return false;
      pt = pde_get_pt (pde);
      if ((pt[pt_no (page)] & flags) != flags
          || pagedir_get_page (pd, page) == NULL)
        return false;
#endif
      if (chunk >= size)
        return true;
      addr += chunk;
      size -= chunk;
    }
  return true;
}

static bool
check_string (const char *string)
{
  uintptr_t addr = (uintptr_t) string;

  while (check_buffer ((const void *) addr, 1, false))
    {
      const char *p = (const char *) addr;
      size_t chunk = PGSIZE - pg_ofs (p);
      size_t i;

      for (i = 0; i < chunk; i++)
        if (p[i] == '\0')
          return true;
      addr += chunk;
    }
  return false;
}

int
fibonacci (int n)
{
  unsigned prev = 0;
  unsigned next = 1;
  int i;

  for (i = 0; i < n; i++)
    {
      unsigned sum = prev + next;
      prev = next;
      next = sum;
    }
  return (int) prev;
}

int
max_of_four_int (int a, int b, int c, int d)
{
  int max = a;
  if (b > max)
    max = b;
  if (c > max)
    max = c;
  if (d > max)
    max = d;
  return max;
}
