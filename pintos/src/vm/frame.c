#include "vm/frame.h"
#include <stdio.h>
#include "vm/page.h"
#include "devices/timer.h"
#include "threads/init.h"
#include "threads/malloc.h"
#include "threads/palloc.h"
#include "threads/synch.h"
#include "threads/vaddr.h"

static struct frame *frames;
static size_t frame_cnt;

static struct lock scan_lock;
static size_t hand;

/* Initialize the frame manager. */
void
frame_init (void)
{
  void *pg;

  lock_init (&scan_lock);

  frames = malloc (sizeof *frames * init_ram_pages);
  if (frames == NULL)
    PANIC ("out of memory allocating page frames");

  while ((pg = palloc_get_page (PAL_USER)) != NULL)
    {
      struct frame *fr = &frames[frame_cnt++];
      lock_init (&fr->lock);
      fr->base = pg;
      fr->page = NULL;
    }
}

/* Try to allocate and lock a frame for PAGE, returning it or NULL. */
static struct frame *
try_frame_alloc_and_lock (struct page *page)
{
  size_t idx;

  lock_acquire (&scan_lock);

  /* First pass: find a free frame. */
  for (idx = 0; idx < frame_cnt; idx++)
    {
      struct frame *fr = &frames[idx];
      if (!lock_try_acquire (&fr->lock))
        continue;
      if (fr->page == NULL)
        {
          fr->page = page;
          lock_release (&scan_lock);
          return fr;
        }
      lock_release (&fr->lock);
    }

  /* Second pass: clock/second-chance style eviction using hand. */
  for (idx = 0; idx < frame_cnt * 2; idx++)
    {
      struct frame *fr = &frames[hand];
      if (++hand >= frame_cnt) hand = 0;

      if (!lock_try_acquire (&fr->lock))
        continue;

      if (fr->page == NULL)
        {
          fr->page = page;
          lock_release (&scan_lock);
          return fr;
        }

      /* Second chance: if recently accessed, skip and clear accessed bit via page layer. */
      if (page_accessed_recently (fr->page))
        {
          lock_release (&fr->lock);
          continue;
        }

      /* Candidate for eviction found: release global scan lock, evict, then repurpose. */
      lock_release (&scan_lock);

      if (!page_out (fr->page))
        {
          lock_release (&fr->lock);
          return NULL;
        }

      fr->page = page;
      return fr;
    }

  lock_release (&scan_lock);
  return NULL;
}

/* Tries hard to allocate and lock a frame for PAGE. */
struct frame *
frame_alloc_and_lock (struct page *page)
{
  size_t attempt;

  for (attempt = 0; attempt < 3; attempt++)
    {
      struct frame *fr = try_frame_alloc_and_lock (page);
      if (fr != NULL)
        {
          ASSERT (lock_held_by_current_thread (&fr->lock));
          return fr;
        }
      timer_msleep (1000);
    }

  return NULL;
}

/* Locks P's frame into memory, if present. */
void
frame_lock (struct page *p)
{
  struct frame *fr = p->frame;
  if (fr != NULL)
    {
      lock_acquire (&fr->lock);
      if (fr != p->frame)
        {
          lock_release (&fr->lock);
          ASSERT (p->frame == NULL);
        }
    }
}

/* Releases frame F for reuse; F must be locked. */
void
frame_free (struct frame *f)
{
  ASSERT (lock_held_by_current_thread (&f->lock));

  /* Mark the frame free again so it can be reused. */
  f->page = NULL;

  lock_release (&f->lock);
}

/* Unlocks frame F, allowing eviction; F must be locked. */
void
frame_unlock (struct frame *f)
{
  ASSERT (lock_held_by_current_thread (&f->lock));
  lock_release (&f->lock);
}
