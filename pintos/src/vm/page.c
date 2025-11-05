#include "vm/page.h"
#include <stdio.h>
#include <string.h>
#include "vm/frame.h"
#include "vm/swap.h"
#include "filesys/file.h"
#include "threads/malloc.h"
#include "threads/thread.h"
#include "userprog/pagedir.h"
#include "threads/vaddr.h"

/* Maximum size of process stack, in bytes. */
#define STACK_MAX (1024 * 1024)

/* Destroys a page, which must be in the current process's
   page table.  Used as a callback for hash_destroy(). */
static void
destroy_page (struct hash_elem *p_, void *aux UNUSED)
{
  struct page *pg = hash_entry (p_, struct page, hash_elem);
  frame_lock (pg);
  if (pg->frame != NULL)
    frame_free (pg->frame);
  free (pg);
}

/* Destroys the current process's page table. */
void
page_exit (void)
{
  struct hash *tbl = thread_current ()->pages;
  if (tbl != NULL)
    hash_destroy (tbl, destroy_page);
}

/* Returns the page containing the given virtual ADDRESS,
   or a null pointer if no such page exists.
   Allocates stack pages as necessary. */
static struct page *
page_for_addr (const void *address)
{
  /* Disallow kernel virtual addresses. */
  if (address >= PHYS_BASE)
    return NULL;

  void *base = pg_round_down (address);

  struct page probe;
  probe.addr = base;

  struct hash_elem *hit = hash_find (thread_current ()->pages, &probe.hash_elem);
  if (hit != NULL)
    return hash_entry (hit, struct page, hash_elem);

  /* Potential stack growth case: allow within 32 bytes of user ESP and within STACK_MAX. */
  void *u_esp = thread_current ()->user_esp;
  if (u_esp == NULL)
    return NULL;

  if (address >= (u_esp - 32) && address >= PHYS_BASE - STACK_MAX)
    return page_allocate (base, false);

  return NULL;
}

/* Locks a frame for page P and pages it in.
   Returns true if successful, false on failure. */
static bool
do_page_in (struct page *p)
{
  /* Acquire a frame. */
  p->frame = frame_alloc_and_lock (p);
  if (p->frame == NULL)
    return false;

  /* Populate frame contents. */
  if (p->sector != (block_sector_t) -1)
    {
      /* From swap. */
      swap_in (p);
    }
  else if (p->file != NULL)
    {
      /* From file. */
      size_t need = p->file_bytes;
      if (need > PGSIZE)
        need = PGSIZE;

      off_t got = file_read_at (p->file, p->frame->base, need, p->file_offset);
      off_t pad = PGSIZE - got;
      memset (p->frame->base + got, 0, pad);
      if (got != (off_t) need)
        printf ("bytes read (%"PROTd") != bytes requested (%zu)\n", got, (size_t) need);
    }
  else
    {
      /* Zero page. */
      memset (p->frame->base, 0, PGSIZE);
    }

  return true;
}

/* Faults in the page containing FAULT_ADDR.
   Returns true if successful, false on failure. */
bool
page_in (void *fault_addr)
{
  /* Require a page table. */
  if (thread_current ()->pages == NULL)
    return false;

  struct page *p = page_for_addr (fault_addr);
  if (p == NULL)
    return false;

  frame_lock (p);
  if (p->frame == NULL)
    {
      if (!do_page_in (p))
        return false;
    }
  ASSERT (lock_held_by_current_thread (&p->frame->lock));

  /* Map frame to user page table. */
  bool ok = pagedir_set_page (thread_current ()->pagedir, p->addr,
                              p->frame->base, !p->read_only);

  /* Release frame lock. */
  frame_unlock (p->frame);

  return ok;
}

/* Evicts page P.
   P must have a locked frame.
   Return true if successful, false on failure. */
bool
page_out (struct page *p)
{
  ASSERT (p->frame != NULL);
  ASSERT (lock_held_by_current_thread (&p->frame->lock));

  /* Clear PTE first to avoid race with dirtying. */
  pagedir_clear_page (p->thread->pagedir, (void *) p->addr);

  /* Check if page was modified. */
  bool dirty = pagedir_is_dirty (p->thread->pagedir, (const void *) p->addr);

  bool ok = false;
  if (!dirty)
    ok = true;

  if (p->file == NULL)
    {
      /* Anonymous: swap out regardless of dirtiness status tracked in PTE. */
      ok = swap_out (p);
    }
  else
    {
      if (dirty)
        {
          if (p->private || p->file_bytes == 0)
            {
              ok = swap_out (p);
            }
          else
            {
              off_t wrote = file_write_at (p->file,
                                           (const void *) p->frame->base,
                                           p->file_bytes,
                                           p->file_offset);
              ok = (wrote == (off_t) p->file_bytes);
            }
        }
    }

  if (ok)
    p->frame = NULL;

  return ok;
}

/* Returns true if page P's data has been accessed recently,
   false otherwise.
   P must have a frame locked into memory. */
bool
page_accessed_recently (struct page *p)
{
  ASSERT (p->frame != NULL);
  ASSERT (lock_held_by_current_thread (&p->frame->lock));

  bool touched = pagedir_is_accessed (p->thread->pagedir, p->addr);
  if (touched)
    pagedir_set_accessed (p->thread->pagedir, p->addr, false);
  return touched;
}

/* Adds a mapping for user virtual address VADDR to the page hash
   table.  Fails if VADDR is already mapped or if memory
   allocation fails. */
struct page *
page_allocate (void *vaddr, bool read_only)
{
  struct page *p = malloc (sizeof *p);
  if (p == NULL)
    return NULL;

  p->addr = pg_round_down (vaddr);
  p->read_only = read_only;
  p->thread = thread_current ();
  p->frame = NULL;
  p->sector = (block_sector_t) -1;
  p->private = !read_only;
  p->file = NULL;
  p->file_offset = 0;
  p->file_bytes = 0;

  struct hash_elem *prior = hash_insert (thread_current ()->pages, &p->hash_elem);
  if (prior != NULL)
    {
      free (p);
      return NULL;
    }

  return p;
}

/* Evicts the page containing address VADDR
   and removes it from the page table. */
void
page_deallocate (void *vaddr)
{
  struct page *p = page_for_addr (vaddr);
  if (p == NULL)
    return;

  frame_lock (p);
  if (p->frame != NULL)
    frame_free (p->frame);

  hash_delete (thread_current ()->pages, &p->hash_elem);
  free (p);
}

/* Returns a hash value for the page that E refers to. */
unsigned
page_hash (const struct hash_elem *e, void *aux UNUSED)
{
  const struct page *p = hash_entry (e, struct page, hash_elem);
  return ((uintptr_t) p->addr) >> PGBITS;
}

/* Returns true if page A precedes page B. */
bool
page_less (const struct hash_elem *a_, const struct hash_elem *b_,
           void *aux UNUSED)
{
  const struct page *a = hash_entry (a_, struct page, hash_elem);
  const struct page *b = hash_entry (b_, struct page, hash_elem);
  return a->addr < b->addr;
}

/* Tries to lock the page containing ADDR into physical memory.
   If WILL_WRITE is true, the page must be writeable;
   otherwise it may be read-only.
   Returns true if successful, false on failure. */
bool
page_lock (const void *addr, bool will_write)
{
  struct page *p = page_for_addr (addr);
  if (p == NULL || (p->read_only && will_write))
    return false;

  frame_lock (p);
  if (p->frame == NULL)
    {
      return do_page_in (p)
          && pagedir_set_page (thread_current ()->pagedir, p->addr,
                               p->frame->base, !p->read_only);
    }
  return true;
}

/* Unlocks a page locked with page_lock(). */
void
page_unlock (const void *addr)
{
  struct page *p = page_for_addr (addr);
  ASSERT (p != NULL);
  frame_unlock (p->frame);
}
