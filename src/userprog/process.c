#include "userprog/process.h"
#include <debug.h>
#include <inttypes.h>
#include <round.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "userprog/gdt.h"
#include "userprog/pagedir.h"
#include "userprog/syscall.h"
#include "userprog/tss.h"
#include "filesys/directory.h"
#include "filesys/file.h"
#include "filesys/filesys.h"
#include "threads/flags.h"
#include "threads/init.h"
#include "threads/interrupt.h"
#include "threads/palloc.h"
#include "threads/malloc.h"
#include "threads/synch.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#ifdef VM
#include "vm/page.h"
#endif

// 스레드가 먼저 해제되어도 부모가 종료 상태를 읽을 수 있어야 함
struct child_status
  {
    tid_t tid;
    int status;
    int refs;
    bool load_success;
    char *cmdline;
    struct dir *parent_cwd;
    struct semaphore loaded;
    struct semaphore exited;
    struct list_elem elem;
  };

struct lock filesys_lock;
static void release_child (struct child_status *);
static thread_func start_process NO_RETURN;
static bool load (const char *cmdline, void (**eip) (void), void **esp);

void
process_init (void)
{
  lock_init (&filesys_lock);
}

static void
release_child (struct child_status *child)
{
  enum intr_level old_level = intr_disable ();
  bool last = --child->refs == 0;
  intr_set_level (old_level);
  if (last)
    free (child);
}

// 자식의 생성뿐 아니라 실행 파일 로딩 결과까지 기다림
tid_t
process_execute (const char *file_name)
{
  char *fn_copy;
  struct child_status *child;
  tid_t tid;

  fn_copy = palloc_get_page (0);
  if (fn_copy == NULL)
    return TID_ERROR;
  if (strlcpy (fn_copy, file_name, PGSIZE) >= PGSIZE)
    {
      palloc_free_page (fn_copy);
      return TID_ERROR;
    }
  child = malloc (sizeof *child);
  if (child == NULL)
    {
      palloc_free_page (fn_copy);
      return TID_ERROR;
    }
  child->status = -1;
  child->refs = 2;
  child->load_success = false;
  child->cmdline = fn_copy;
  child->parent_cwd = thread_current ()->cwd;
  sema_init (&child->loaded, 0);
  sema_init (&child->exited, 0);

  tid = thread_create (file_name, PRI_DEFAULT, start_process, child);
  if (tid == TID_ERROR)
    {
      palloc_free_page (fn_copy);
      free (child);
      return TID_ERROR;
    }
  child->tid = tid;
  list_push_back (&thread_current ()->children, &child->elem);
  sema_down (&child->loaded);
  if (!child->load_success)
    {
      process_wait (tid);
      return TID_ERROR;
    }
  return tid;
}

/* A thread function that loads a user process and starts it
   running. */
static void
start_process (void *file_name_)
{
  struct child_status *child = file_name_;
  char *save_ptr;
  struct intr_frame if_;
  bool success;

  /* Initialize interrupt frame and load executable. */
  memset (&if_, 0, sizeof if_);
  if_.gs = if_.fs = if_.es = if_.ds = if_.ss = SEL_UDSEG;
  if_.cs = SEL_UCSEG;
  if_.eflags = FLAG_IF | FLAG_MBS;
  thread_current ()->child_status = child;
  lock_acquire (&filesys_lock);
  if (child->parent_cwd != NULL)
    thread_current ()->cwd = dir_reopen (child->parent_cwd);
  success = (child->parent_cwd == NULL || thread_current ()->cwd != NULL)
            && load (child->cmdline, &if_.eip, &if_.esp);
  lock_release (&filesys_lock);
  // 종료 메시지에는 길이가 제한된 thread 이름 대신 전체 파일명을 씀
  strtok_r (child->cmdline, " ", &save_ptr);
  child->load_success = success;
  sema_up (&child->loaded);

  /* If load failed, quit. */
  if (!success) 
    thread_exit ();

  /* Start the user process by simulating a return from an
     interrupt, implemented by intr_exit (in
     threads/intr-stubs.S).  Because intr_exit takes all of its
     arguments on the stack in the form of a `struct intr_frame',
     we just point the stack pointer (%esp) to our stack frame
     and jump to it. */
  asm volatile ("movl %0, %%esp; jmp intr_exit" : : "g" (&if_) : "memory");
  NOT_REACHED ();
}

/* Waits for thread TID to die and returns its exit status.  If
   it was terminated by the kernel (i.e. killed due to an
   exception), returns -1.  If TID is invalid or if it was not a
   child of the calling process, or if process_wait() has already
   been successfully called for the given TID, returns -1
   immediately, without waiting.
 */
int
process_wait (tid_t child_tid)
{
  struct list *children = &thread_current ()->children;
  struct list_elem *e;

  for (e = list_begin (children); e != list_end (children); e = list_next (e))
    {
      struct child_status *child = list_entry (e, struct child_status, elem);
      if (child->tid == child_tid)
        {
          int status;
          list_remove (e);
          sema_down (&child->exited);
          status = child->status;
          release_child (child);
          return status;
        }
    }
  return -1;
}

/* Free the current process's resources. */
void
process_exit (void)
{
  struct thread *cur = thread_current ();
  uint32_t *pd;
  struct child_status *child = cur->child_status;

  syscall_close_files ();
#ifdef VM
  vm_space_destroy ();
#endif
  lock_acquire (&filesys_lock);
  dir_close (cur->cwd);
  cur->cwd = NULL;
  file_close (cur->executable_file);
  cur->executable_file = NULL;
  lock_release (&filesys_lock);

  if (child != NULL)
    {
      if (child->load_success)
        {
          const char *name = child->cmdline;
          while (*name == ' ')
            name++;
          printf ("%s: exit(%d)\n", name, cur->exit_status);
        }
      palloc_free_page (child->cmdline);
    }
  while (!list_empty (&cur->children))
    release_child (list_entry (list_pop_front (&cur->children),
                               struct child_status, elem));

  /* Destroy the current process's page directory and switch back
     to the kernel-only page directory. */
  pd = cur->pagedir;
  if (pd != NULL) 
    {
      /* Correct ordering here is crucial.  We must set
         cur->pagedir to NULL before switching page directories,
         so that a timer interrupt can't switch back to the
         process page directory.  We must activate the base page
         directory before destroying the process's page
         directory, or our active page directory will be one
         that's been freed (and cleared). */
      cur->pagedir = NULL;
      pagedir_activate (NULL);
      pagedir_destroy (pd);
    }
  if (child != NULL)
    {
      child->status = cur->exit_status;
      sema_up (&child->exited);
      cur->child_status = NULL;
      release_child (child);
    }
}

/* Sets up the CPU for running user code in the current
   thread.
   This function is called on every context switch. */
void
process_activate (void)
{
  struct thread *t = thread_current ();

  /* Activate thread's page tables. */
  pagedir_activate (t->pagedir);

  /* Set thread's kernel stack for use in processing
     interrupts. */
  tss_update ();
}

/* We load ELF binaries.  The following definitions are taken
   from the ELF specification, [ELF1], more-or-less verbatim.  */

/* ELF types.  See [ELF1] 1-2. */
typedef uint32_t Elf32_Word, Elf32_Addr, Elf32_Off;
typedef uint16_t Elf32_Half;

/* For use with ELF types in printf(). */
#define PE32Wx PRIx32   /* Print Elf32_Word in hexadecimal. */
#define PE32Ax PRIx32   /* Print Elf32_Addr in hexadecimal. */
#define PE32Ox PRIx32   /* Print Elf32_Off in hexadecimal. */
#define PE32Hx PRIx16   /* Print Elf32_Half in hexadecimal. */

/* Executable header.  See [ELF1] 1-4 to 1-8.
   This appears at the very beginning of an ELF binary. */
struct Elf32_Ehdr
  {
    unsigned char e_ident[16];
    Elf32_Half    e_type;
    Elf32_Half    e_machine;
    Elf32_Word    e_version;
    Elf32_Addr    e_entry;
    Elf32_Off     e_phoff;
    Elf32_Off     e_shoff;
    Elf32_Word    e_flags;
    Elf32_Half    e_ehsize;
    Elf32_Half    e_phentsize;
    Elf32_Half    e_phnum;
    Elf32_Half    e_shentsize;
    Elf32_Half    e_shnum;
    Elf32_Half    e_shstrndx;
  };

/* Program header.  See [ELF1] 2-2 to 2-4.
   There are e_phnum of these, starting at file offset e_phoff
   (see [ELF1] 1-6). */
struct Elf32_Phdr
  {
    Elf32_Word p_type;
    Elf32_Off  p_offset;
    Elf32_Addr p_vaddr;
    Elf32_Addr p_paddr;
    Elf32_Word p_filesz;
    Elf32_Word p_memsz;
    Elf32_Word p_flags;
    Elf32_Word p_align;
  };

/* Values for p_type.  See [ELF1] 2-3. */
#define PT_NULL    0            /* Ignore. */
#define PT_LOAD    1            /* Loadable segment. */
#define PT_DYNAMIC 2            /* Dynamic linking info. */
#define PT_INTERP  3            /* Name of dynamic loader. */
#define PT_NOTE    4            /* Auxiliary info. */
#define PT_SHLIB   5            /* Reserved. */
#define PT_PHDR    6            /* Program header table. */
#define PT_STACK   0x6474e551   /* Stack segment. */

/* Flags for p_flags.  See [ELF3] 2-3 and 2-4. */
#define PF_X 1          /* Executable. */
#define PF_W 2          /* Writable. */
#define PF_R 4          /* Readable. */

static bool setup_stack (void **esp);
static bool validate_segment (const struct Elf32_Phdr *, struct file *);
static bool load_segment (struct file *file, off_t ofs, uint8_t *upage,
                          uint32_t read_bytes, uint32_t zero_bytes,
                          bool writable);

/* Loads an ELF executable from FILE_NAME into the current thread.
   Stores the executable's entry point into *EIP
   and its initial stack pointer into *ESP.
   Returns true if successful, false otherwise. */
bool
load (const char *file_name, void (**eip) (void), void **esp) 
{
  struct thread *t = thread_current ();
  struct Elf32_Ehdr ehdr;
  struct file *file = NULL;
  off_t file_ofs;
  bool success = false;
  char *cmdline = NULL;
  char **argv = NULL;
  char *token, *save_ptr;
  int i;

  // ELF를 열기 위해 실행 파일명만 먼저 분리함
  cmdline = palloc_get_page (0);
  if (cmdline == NULL)
    goto done;
  if (strlcpy (cmdline, file_name, PGSIZE) >= PGSIZE)
    goto done;
  token = strtok_r (cmdline, " ", &save_ptr);
  if (token == NULL)
    goto done;
  file_name = token;
  strlcpy (t->name, file_name, sizeof t->name);

  /* Allocate and activate page directory. */
  t->pagedir = pagedir_create ();
  if (t->pagedir == NULL) 
    goto done;
  process_activate ();

#ifdef VM
  if (!vm_space_init ())
    goto done;
#endif

  /* Open executable file. */
  file = filesys_open (file_name);
  if (file == NULL) 
    {
      printf ("load: %s: open failed\n", file_name);
      goto done; 
    }

  // load의 FS 접근은 호출자가 잡은 filesys_lock으로 보호함
  file_deny_write (file);
  /* Read and verify executable header. */
  if (file_read (file, &ehdr, sizeof ehdr) != sizeof ehdr
      || memcmp (ehdr.e_ident, "\177ELF\1\1\1", 7)
      || ehdr.e_type != 2
      || ehdr.e_machine != 3
      || ehdr.e_version != 1
      || ehdr.e_phentsize != sizeof (struct Elf32_Phdr)
      || ehdr.e_phnum > 1024) 
    {
      printf ("load: %s: error loading executable\n", file_name);
      goto done; 
    }

  /* Read program headers. */
  file_ofs = ehdr.e_phoff;
  for (i = 0; i < ehdr.e_phnum; i++) 
    {
      struct Elf32_Phdr phdr;

      if (file_ofs < 0 || file_ofs > file_length (file))
        goto done;
      file_seek (file, file_ofs);

      if (file_read (file, &phdr, sizeof phdr) != sizeof phdr)
        goto done;
      file_ofs += sizeof phdr;
      switch (phdr.p_type) 
        {
        case PT_NULL:
        case PT_NOTE:
        case PT_PHDR:
        case PT_STACK:
        default:
          /* Ignore this segment. */
          break;
        case PT_DYNAMIC:
        case PT_INTERP:
        case PT_SHLIB:
          goto done;
        case PT_LOAD:
          if (validate_segment (&phdr, file)) 
            {
              bool writable = (phdr.p_flags & PF_W) != 0;
              uint32_t file_page = phdr.p_offset & ~PGMASK;
              uint32_t mem_page = phdr.p_vaddr & ~PGMASK;
              uint32_t page_offset = phdr.p_vaddr & PGMASK;
              uint32_t read_bytes, zero_bytes;
              if (phdr.p_filesz > 0)
                {
                  /* Normal segment.
                     Read initial part from disk and zero the rest. */
                  read_bytes = page_offset + phdr.p_filesz;
                  zero_bytes = (ROUND_UP (page_offset + phdr.p_memsz, PGSIZE)
                                - read_bytes);
                }
              else 
                {
                  /* Entirely zero.
                     Don't read anything from disk. */
                  read_bytes = 0;
                  zero_bytes = ROUND_UP (page_offset + phdr.p_memsz, PGSIZE);
                }
              if (!load_segment (file, file_page, (void *) mem_page,
                                 read_bytes, zero_bytes, writable))
                goto done;
            }
          else
            goto done;
          break;
        }
    }

  /* Set up stack. */
  if (!setup_stack (esp))
    goto done;

  {
    size_t size = 0;
    size_t padding;
    char *sp = *esp;
    char **user_argv;
    int argc = 0;

    // 인자를 모두 파싱한 뒤 사용자 스택에 배치함
    argv = palloc_get_page (0);
    if (argv == NULL)
      goto done;
    for (; token != NULL; token = strtok_r (NULL, " ", &save_ptr))
      {
        if ((size_t) argc >= PGSIZE / sizeof *argv)
          goto done;
        argv[argc++] = token;
      }

    // 문자열뿐 아니라 포인터와 호출 프레임도 한 페이지 안에 들어가야 함
    for (i = 0; i < argc; i++)
      {
        size_t length = strlen (argv[i]) + 1;
        if (length > PGSIZE - size)
          goto done;
        size += length;
      }
    padding = (4 - size % 4) % 4;
    if (size + padding > PGSIZE
        || (size_t) argc + 4 > (PGSIZE - size - padding) / 4)
      goto done;

    for (i = argc - 1; i >= 0; i--)
      {
        size_t length = strlen (argv[i]) + 1;
        sp -= length;
        memcpy (sp, argv[i], length);
        argv[i] = sp;
      }
    sp -= padding;
    memset (sp, 0, padding);
    sp -= sizeof (char *);
    *(char **) sp = NULL;
    for (i = argc - 1; i >= 0; i--)
      {
        sp -= sizeof (char *);
        *(char **) sp = argv[i];
      }
    user_argv = (char **) sp;
    sp -= sizeof (char **);
    *(char ***) sp = user_argv;
    sp -= sizeof (int);
    *(int *) sp = argc;
    sp -= sizeof (void *);
    *(void **) sp = NULL;
    *esp = sp;
  }

  /* Start address. */
  *eip = (void (*) (void)) ehdr.e_entry;

  success = true;
  t->executable_file = file;
  file = NULL;

 done:
  /* We arrive here whether the load is successful or not. */
  file_close (file);
  palloc_free_page (argv);
  palloc_free_page (cmdline);
  return success;
}

/* load() helpers. */

#ifndef VM
static bool install_page (void *upage, void *kpage, bool writable);
#endif

/* Checks whether PHDR describes a valid, loadable segment in
   FILE and returns true if so, false otherwise. */
static bool
validate_segment (const struct Elf32_Phdr *phdr, struct file *file) 
{
  /* p_offset and p_vaddr must have the same page offset. */
  if ((phdr->p_offset & PGMASK) != (phdr->p_vaddr & PGMASK)) 
    return false; 

  /* p_offset must point within FILE. */
  if (phdr->p_offset > (Elf32_Off) file_length (file)) 
    return false;

  /* p_memsz must be at least as big as p_filesz. */
  if (phdr->p_memsz < phdr->p_filesz) 
    return false; 

  /* The segment must not be empty. */
  if (phdr->p_memsz == 0)
    return false;
  
  /* The virtual memory region must both start and end within the
     user address space range. */
  if (!is_user_vaddr ((void *) phdr->p_vaddr))
    return false;
  if (!is_user_vaddr ((void *) (phdr->p_vaddr + phdr->p_memsz)))
    return false;

  /* The region cannot "wrap around" across the kernel virtual
     address space. */
  if (phdr->p_vaddr + phdr->p_memsz < phdr->p_vaddr)
    return false;

  /* Disallow mapping page 0.
     Not only is it a bad idea to map page 0, but if we allowed
     it then user code that passed a null pointer to system calls
     could quite likely panic the kernel by way of null pointer
     assertions in memcpy(), etc. */
  if (phdr->p_vaddr < PGSIZE)
    return false;

  /* It's okay. */
  return true;
}

/* Loads a segment starting at offset OFS in FILE at address
   UPAGE.  In total, READ_BYTES + ZERO_BYTES bytes of virtual
   memory are initialized, as follows:

        - READ_BYTES bytes at UPAGE must be read from FILE
          starting at offset OFS.

        - ZERO_BYTES bytes at UPAGE + READ_BYTES must be zeroed.

   The pages initialized by this function must be writable by the
   user process if WRITABLE is true, read-only otherwise.

   Return true if successful, false if a memory allocation error
   or disk read error occurs. */
static bool
load_segment (struct file *file, off_t ofs, uint8_t *upage,
              uint32_t read_bytes, uint32_t zero_bytes, bool writable) 
{
  ASSERT ((read_bytes + zero_bytes) % PGSIZE == 0);
  ASSERT (pg_ofs (upage) == 0);
  ASSERT (ofs % PGSIZE == 0);

  file_seek (file, ofs);
  while (read_bytes > 0 || zero_bytes > 0) 
    {
      /* Calculate how to fill this page.
         We will read PAGE_READ_BYTES bytes from FILE
         and zero the final PAGE_ZERO_BYTES bytes. */
      size_t page_read_bytes = read_bytes < PGSIZE ? read_bytes : PGSIZE;
      size_t page_zero_bytes = PGSIZE - page_read_bytes;

#ifdef VM
      if (!vm_add_page (upage, writable, file, ofs, page_read_bytes))
        return false;
      ofs += page_read_bytes;
#else
      /* Get a page of memory. */
      uint8_t *kpage = palloc_get_page (PAL_USER);
      if (kpage == NULL)
        return false;

      /* Load this page. */
      if (file_read (file, kpage, page_read_bytes) != (int) page_read_bytes)
        {
          palloc_free_page (kpage);
          return false; 
        }
      memset (kpage + page_read_bytes, 0, page_zero_bytes);

      /* Add the page to the process's address space. */
      if (!install_page (upage, kpage, writable)) 
        {
          palloc_free_page (kpage);
          return false; 
        }
#endif

      /* Advance. */
      read_bytes -= page_read_bytes;
      zero_bytes -= page_zero_bytes;
      upage += PGSIZE;
    }
  return true;
}

/* Create a minimal stack by mapping a zeroed page at the top of
   user virtual memory. */
static bool
setup_stack (void **esp) 
{
#ifdef VM
  if (!vm_fault ((uint8_t *) PHYS_BASE - sizeof (void *), true, PHYS_BASE))
    return false;
  *esp = PHYS_BASE;
  return true;
#else
  uint8_t *kpage;
  bool success = false;

  kpage = palloc_get_page (PAL_USER | PAL_ZERO);
  if (kpage != NULL) 
    {
      success = install_page (((uint8_t *) PHYS_BASE) - PGSIZE, kpage, true);
      if (success)
        *esp = PHYS_BASE;
      else
        palloc_free_page (kpage);
    }
  return success;
#endif
}

#ifndef VM
/* Adds a mapping from user virtual address UPAGE to kernel
   virtual address KPAGE to the page table.
   If WRITABLE is true, the user process may modify the page;
   otherwise, it is read-only.
   UPAGE must not already be mapped.
   KPAGE should probably be a page obtained from the user pool
   with palloc_get_page().
   Returns true on success, false if UPAGE is already mapped or
   if memory allocation fails. */
static bool
install_page (void *upage, void *kpage, bool writable)
{
  struct thread *t = thread_current ();

  /* Verify that there's not already a page at that virtual
     address, then map our page there. */
  return (pagedir_get_page (t->pagedir, upage) == NULL
          && pagedir_set_page (t->pagedir, upage, kpage, writable));
}
#endif
