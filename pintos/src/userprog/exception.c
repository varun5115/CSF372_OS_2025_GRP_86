#include "userprog/exception.h"
#include <inttypes.h>
#include <stdio.h>
#include "userprog/gdt.h"
#include "threads/interrupt.h"
#include "threads/thread.h"
#include "vm/page.h"

/* Number of page faults processed. */
static long long page_fault_cnt;

static void kill (struct intr_frame *);
static void page_fault (struct intr_frame *);

/* Registers handlers for interrupts that can be caused by user programs. */
void
exception_init (void)
{
  /* DPL==3: user-invocable exceptions. */
  intr_register_int (3, 3, INTR_ON,  kill, "#BP Breakpoint Exception");
  intr_register_int (4, 3, INTR_ON,  kill, "#OF Overflow Exception");
  intr_register_int (5, 3, INTR_ON,  kill, "#BR BOUND Range Exceeded Exception");

  /* DPL==0: not directly invocable by users (may occur indirectly). */
  intr_register_int (0, 0, INTR_ON,  kill, "#DE Divide Error");
  intr_register_int (1, 0, INTR_ON,  kill, "#DB Debug Exception");
  intr_register_int (6, 0, INTR_ON,  kill, "#UD Invalid Opcode Exception");
  intr_register_int (7, 0, INTR_ON,  kill, "#NM Device Not Available Exception");
  intr_register_int (11, 0, INTR_ON, kill, "#NP Segment Not Present");
  intr_register_int (12, 0, INTR_ON, kill, "#SS Stack Fault Exception");
  intr_register_int (13, 0, INTR_ON, kill, "#GP General Protection Exception");
  intr_register_int (16, 0, INTR_ON, kill, "#MF x87 FPU Floating-Point Error");
  intr_register_int (19, 0, INTR_ON, kill, "#XF SIMD Floating-Point Exception");

  /* Page faults: keep interrupts off to preserve CR2 until read. */
  intr_register_int (14, 0, INTR_OFF, page_fault, "#PF Page-Fault Exception");
}

/* Prints exception statistics. */
void
exception_print_stats (void)
{
  printf ("Exception: %lld page faults\n", page_fault_cnt);
}

/* Handler for an exception (probably) caused by a user process. */
static void
kill (struct intr_frame *f)
{
  /* Origin depends on code segment. */
  switch (f->cs)
    {
    case SEL_UCSEG:
      /* User mode: terminate the process. */
      printf ("%s: dying due to interrupt %#04x (%s).\n",
              thread_name (), f->vec_no, intr_name (f->vec_no));
      intr_dump_frame (f);
      thread_exit ();
      /* no break; unreachable */

    case SEL_KCSEG:
      /* Kernel mode: treat as kernel bug. */
      intr_dump_frame (f);
      PANIC ("Kernel bug - unexpected interrupt in kernel");

    default:
      /* Unknown segment: terminate. */
      printf ("Interrupt %#04x (%s) in unknown segment %04x\n",
              f->vec_no, intr_name (f->vec_no), f->cs);
      thread_exit ();
    }
}

/* Page fault handler: skeleton suitable for demand paging. */
static void
page_fault (struct intr_frame *f)
{
  bool not_present;  /* True: page not present; false: protection violation. */
  bool is_write;     /* True: attempted write; false: read. */
  bool from_user;    /* True: user-mode access; false: kernel-mode. */
  void *fault_addr;  /* Address that triggered the fault. */

  /* Read CR2 into fault_addr. */
  asm ("movl %%cr2, %0" : "=r" (fault_addr));

  /* Re-enable interrupts after capturing CR2. */
  intr_enable ();

  /* Count the fault. */
  page_fault_cnt++;

  /* Decode error code flags. */
  not_present = (f->error_code & PF_P) == 0;
  is_write    = (f->error_code & PF_W) != 0;
  from_user   = (f->error_code & PF_U) != 0;

  /* Track user stack pointer on user faults. */
  if (from_user)
    thread_current ()->user_esp = f->esp;

  /* Demand paging path: only attempt to page in not-present user faults. */
  if (not_present && from_user)
    {
      if (page_in (fault_addr))
        return;
    }

  /* Unhandled fault: report and terminate. */
  printf ("Page fault at %p: %s error %s page in %s context.\n",
          fault_addr,
          not_present ? "not present" : "rights violation",
          is_write ? "writing" : "reading",
          from_user ? "user" : "kernel");
  kill (f);
}
