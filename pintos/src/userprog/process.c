#include "userprog/process.h"
#include <debug.h>
#include <inttypes.h>
#include <round.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "userprog/gdt.h"
#include "userprog/pagedir.h"
#include "userprog/tss.h"
#include "filesys/directory.h"
#include "filesys/file.h"
#include "filesys/filesys.h"
#include "threads/flags.h"
#include "threads/init.h"
#include "threads/interrupt.h"
#include "threads/malloc.h"
#include "threads/palloc.h"
#include "threads/thread.h"
#include "threads/vaddr.h"
#include "vm/page.h"
#include "vm/frame.h"

static thread_func start_process NO_RETURN;
static bool load (const char *cmd_line, void (**eip) (void), void **esp);

/* Shared between process_execute() and the child’s start_process(). */
struct exec_info
{
  const char *file_name;            /* Program to load. */
  struct semaphore load_done;       /* Signals when load completes. */
  struct wait_status *wait_status;  /* Child’s wait status. */
  bool success;                     /* Load outcome. */
};

/* Starts a new thread running a user program loaded from FILENAME. */
tid_t
process_execute (const char *file_name)
{
  struct exec_info info;
  char tname[16];
  char *rest = NULL;
  tid_t tid = TID_ERROR;

  /* Initialize rendezvous object. */
  info.file_name = file_name;
  sema_init (&info.load_done, 0);

  /* Derive thread name (first token). */
  strlcpy (tname, file_name, sizeof tname);
  strtok_r (tname, " ", &rest);

  /* Create the user process thread. */
  tid = thread_create (tname, PRI_DEFAULT, start_process, &info);
  if (tid != TID_ERROR)
    {
      sema_down (&info.load_done);
      if (info.success)
        list_push_back (&thread_current ()->children, &info.wait_status->elem);
      else
        tid = TID_ERROR;
    }

  return tid;
}

/* Thread entry: load the executable and start user mode. */
static void
start_process (void *exec_)
{
  struct exec_info *info = exec_;
  struct intr_frame iframe;
  bool ok = false;

  /* Prepare user-mode frame and load binary. */
  memset (&iframe, 0, sizeof iframe);
  iframe.gs = iframe.fs = iframe.es = iframe.ds = iframe.ss = SEL_UDSEG;
  iframe.cs = SEL_UCSEG;
  iframe.eflags = FLAG_IF | FLAG_MBS;
  ok = load (info->file_name, &iframe.eip, &iframe.esp);

  /* Allocate wait_status on success. */
  if (ok)
    {
      info->wait_status = thread_current ()->wait_status =
        malloc (sizeof *info->wait_status);
      ok = (info->wait_status != NULL);
    }

  /* Initialize wait_status if present. */
  if (ok)
    {
      lock_init (&info->wait_status->lock);
      info->wait_status->ref_cnt = 2;
      info->wait_status->tid = thread_current ()->tid;
      sema_init (&info->wait_status->dead, 0);
    }

  /* Signal parent and possibly exit. */
  info->success = ok;
  sema_up (&info->load_done);
  if (!ok)
    thread_exit ();

  /* Switch to user mode by simulating an interrupt return. */
  asm volatile ("movl %0, %%esp; jmp intr_exit" : : "g" (&iframe) : "memory");
  NOT_REACHED ();
}

/* Drop a reference to CS, freeing when it reaches zero. */
static void
release_child (struct wait_status *cs)
{
  int refs_left;

  lock_acquire (&cs->lock);
  refs_left = --cs->ref_cnt;
  lock_release (&cs->lock);

  if (refs_left == 0)
    free (cs);
}

/* Wait for child_tid to exit and return its exit status or -1 on error. */
int
process_wait (tid_t child_tid)
{
  struct thread *cur = thread_current ();
  struct list_elem *it;

  for (it = list_begin (&cur->children); it != list_end (&cur->children); it = list_next (it))
    {
      struct wait_status *cs = list_entry (it, struct wait_status, elem);
      if (cs->tid == child_tid)
        {
          int code;
          list_remove (it);
          sema_down (&cs->dead);
          code = cs->exit_code;
          release_child (cs);
          return code;
        }
    }
  return -1;
}

/* Free current process resources. */
void
process_exit (void)
{
  struct thread *cur = thread_current ();
  struct list_elem *it, *nxt;
  uint32_t *pd;

  printf ("%s: exit(%d)\n", cur->name, cur->exit_code);

  /* Notify parent. */
  if (cur->wait_status != NULL)
    {
      struct wait_status *cs = cur->wait_status;
      cs->exit_code = cur->exit_code;
      sema_up (&cs->dead);
      release_child (cs);
    }

  /* Release remaining children entries. */
  for (it = list_begin (&cur->children); it != list_end (&cur->children); it = nxt)
    {
      struct wait_status *cs = list_entry (it, struct wait_status, elem);
      nxt = list_remove (it);
      release_child (cs);
    }

  /* Tear down supplemental page table. */
  page_exit ();

  /* Close executable and allow writes. */
  file_close (cur->bin_file);

  /* Switch away and destroy page directory. */
  pd = cur->pagedir;
  if (pd != NULL)
    {
      cur->pagedir = NULL;
      pagedir_activate (NULL);
      pagedir_destroy (pd);
    }
}

/* Activate CPU state for current thread. */
void
process_activate (void)
{
  struct thread *t = thread_current ();

  /* Activate address space. */
  pagedir_activate (t->pagedir);

  /* Update kernel stack for interrupts. */
  tss_update ();
}

/* ELF basics. */
typedef uint32_t Elf32_Word, Elf32_Addr, Elf32_Off;
typedef uint16_t Elf32_Half;

#define PE32Wx PRIx32
#define PE32Ax PRIx32
#define PE32Ox PRIx32
#define PE32Hx PRIx16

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

#define PT_NULL    0
#define PT_LOAD    1
#define PT_DYNAMIC 2
#define PT_INTERP  3
#define PT_NOTE    4
#define PT_SHLIB   5
#define PT_PHDR    6
#define PT_STACK   0x6474e551

#define PF_X 1
#define PF_W 2
#define PF_R 4

static bool setup_stack (const char *cmd_line, void **esp);
static bool validate_segment (const struct Elf32_Phdr *, struct file *);
static bool load_segment (struct file *file, off_t ofs, uint8_t *upage,
                          uint32_t read_bytes, uint32_t zero_bytes,
                          bool writable);

/* Load ELF from cmd_line into current thread’s address space. */
bool
load (const char *cmd_line, void (**eip) (void), void **esp)
{
  struct thread *t = thread_current ();
  char fname[NAME_MAX + 2];
  struct Elf32_Ehdr ehdr;
  struct file *f = NULL;
  off_t phofs = 0;
  bool ok = false;
  char *spc = NULL;
  int idx = 0;

  /* Create and activate page directory. */
  t->pagedir = pagedir_create ();
  if (t->pagedir == NULL)
    goto done;
  process_activate ();

  /* Initialize supplemental page table. */
  t->pages = malloc (sizeof *t->pages);
  if (t->pages == NULL)
    goto done;
  hash_init (t->pages, page_hash, page_less, NULL);

  /* Parse binary name from command line (strip leading spaces, take first token). */
  while (*cmd_line == ' ')
    cmd_line++;
  strlcpy (fname, cmd_line, sizeof fname);
  spc = strchr (fname, ' ');
  if (spc != NULL)
    *spc = '\0';

  /* Open the executable and deny writes. */
  t->bin_file = f = filesys_open (fname);
  if (f == NULL)
    {
      printf ("load: %s: open failed\n", fname);
      goto done;
    }
  file_deny_write (t->bin_file);

  /* Read ELF header and validate. */
  if (file_read (f, &ehdr, sizeof ehdr) != (int) sizeof ehdr
      || memcmp (ehdr.e_ident, "\177ELF\1\1\1", 7)
      || ehdr.e_type != 2
      || ehdr.e_machine != 3
      || ehdr.e_version != 1
      || ehdr.e_phentsize != sizeof (struct Elf32_Phdr)
      || ehdr.e_phnum > 1024)
    {
      printf ("load: %s: error loading executable\n", fname);
      goto done;
    }

  /* Iterate program headers. */
  phofs = ehdr.e_phoff;
  for (idx = 0; idx < ehdr.e_phnum; idx++)
    {
      struct Elf32_Phdr ph;

      if (phofs < 0 || phofs > file_length (f))
        goto done;
      file_seek (f, phofs);

      if (file_read (f, &ph, sizeof ph) != (int) sizeof ph)
        goto done;
      phofs += sizeof ph;

      switch (ph.p_type)
        {
        case PT_NULL:
        case PT_NOTE:
        case PT_PHDR:
        case PT_STACK:
          /* Ignored segment types. */
          break;

        case PT_DYNAMIC:
        case PT_INTERP:
        case PT_SHLIB:
          goto done;

        case PT_LOAD:
          if (validate_segment (&ph, f))
            {
              bool wr = (ph.p_flags & PF_W) != 0;
              uint32_t file_page = ph.p_offset & ~PGMASK;
              uint32_t mem_page  = ph.p_vaddr & ~PGMASK;
              uint32_t page_ofs  = ph.p_vaddr & PGMASK;
              uint32_t rd = 0, zr = 0;

              if (ph.p_filesz > 0)
                {
                  rd = page_ofs + ph.p_filesz;
                  zr = (ROUND_UP (page_ofs + ph.p_memsz, PGSIZE) - rd);
                }
              else
                {
                  rd = 0;
                  zr = ROUND_UP (page_ofs + ph.p_memsz, PGSIZE);
                }

              if (!load_segment (f, file_page, (void *) mem_page, rd, zr, wr))
                goto done;
            }
          else
            goto done;
          break;

        default:
          /* Unknown type: ignore by default path above. */
          break;
        }
    }

  /* Build initial user stack and entry point. */
  if (!setup_stack (cmd_line, esp))
    goto done;
  *eip = (void (*) (void)) ehdr.e_entry;

  ok = true;

done:
  return ok;
}

/* Validate a loadable segment header. */
static bool
validate_segment (const struct Elf32_Phdr *phdr, struct file *file)
{
  if ((phdr->p_offset & PGMASK) != (phdr->p_vaddr & PGMASK))
    return false;

  if (phdr->p_offset > (Elf32_Off) file_length (file))
    return false;

  if (phdr->p_memsz < phdr->p_filesz)
    return false;

  if (phdr->p_memsz == 0)
    return false;

  if (!is_user_vaddr ((void *) phdr->p_vaddr))
    return false;
  if (!is_user_vaddr ((void *) (phdr->p_vaddr + phdr->p_memsz)))
    return false;

  if (phdr->p_vaddr + phdr->p_memsz < phdr->p_vaddr)
    return false;

  if (phdr->p_vaddr < PGSIZE)
    return false;

  return true;
}

/* Load a segment from FILE at OFS to UPAGE, initializing READ_BYTES + ZERO_BYTES. */
static bool
load_segment (struct file *file, off_t ofs, uint8_t *upage,
              uint32_t read_bytes, uint32_t zero_bytes, bool writable)
{
  ASSERT ((read_bytes + zero_bytes) % PGSIZE == 0);
  ASSERT (pg_ofs (upage) == 0);
  ASSERT (ofs % PGSIZE == 0);

  while (read_bytes > 0 || zero_bytes > 0)
    {
      size_t take = read_bytes < PGSIZE ? read_bytes : PGSIZE;
      size_t pad  = PGSIZE - take;

      struct page *p = page_allocate (upage, !writable);
      if (p == NULL)
        return false;

      if (take > 0)
        {
          p->file = file;
          p->file_offset = ofs;
          p->file_bytes = take;
        }

      read_bytes -= take;
      zero_bytes -= pad;
      ofs += (off_t) take;
      upage += PGSIZE;
    }
  return true;
}

/* Reverse argv in place. */
static void
reverse (int argc, char **argv)
{
  for (; argc > 1; argc -= 2, argv++)
    {
      char *tmp = argv[0];
      argv[0] = argv[argc - 1];
      argv[argc - 1] = tmp;
    }
}

/* Push SIZE bytes from BUF onto kernel stack page KPAGE at *OFS (rounded to 4B). */
static void *
push (uint8_t *kpage, size_t *ofs, const void *buf, size_t size)
{
  size_t padded = ROUND_UP (size, sizeof (uint32_t));
  if (*ofs < padded)
    return NULL;

  *ofs -= padded;
  memcpy (kpage + *ofs + (padded - size), buf, size);
  return kpage + *ofs + (padded - size);
}

/* Build initial user stack with arguments parsed from CMD_LINE. */
static bool
init_cmd_line (uint8_t *kpage, uint8_t *upage, const char *cmd_line, void **esp)
{
  size_t ofs = PGSIZE;
  char *const nullp = NULL;
  char *line_copy = NULL;
  char *karg = NULL, *save = NULL;
  int argc = 0;
  char **argv = NULL;

  /* Copy full command string. */
  line_copy = push (kpage, &ofs, cmd_line, strlen (cmd_line) + 1);
  if (line_copy == NULL)
    return false;

  if (push (kpage, &ofs, &nullp, sizeof nullp) == NULL)
    return false;

  /* Tokenize and push pointers to args in reverse (stack grows down). */
  for (karg = strtok_r (line_copy, " ", &save); karg != NULL;
       karg = strtok_r (NULL, " ", &save))
    {
      void *uarg = upage + (karg - (char *) kpage);
      if (push (kpage, &ofs, &uarg, sizeof uarg) == NULL)
        return false;
      argc++;
    }

  /* Reverse argv to correct order. */
  argv = (char **) (upage + ofs);
  reverse (argc, (char **) (kpage + ofs));

  /* Push argv, argc, and fake return address. */
  if (push (kpage, &ofs, &argv, sizeof argv) == NULL
      || push (kpage, &ofs, &argc, sizeof argc) == NULL
      || push (kpage, &ofs, &nullp, sizeof nullp) == NULL)
    return false;

  *esp = upage + ofs;
  return true;
}

/* Create a minimal stack at top of user memory and map it. */
static bool
setup_stack (const char *cmd_line, void **esp)
{
  struct page *p = page_allocate (((uint8_t *) PHYS_BASE) - PGSIZE, false);
  if (p != NULL)
    {
      p->frame = frame_alloc_and_lock (p);
      if (p->frame != NULL)
        {
          bool ok;
          p->read_only = false;
          p->private = false;
          ok = init_cmd_line (p->frame->base, p->addr, cmd_line, esp);
          frame_unlock (p->frame);
          return ok;
        }
    }
  return false;
}
