#ifndef THREADS_THREAD_H
#define THREADS_THREAD_H

#include <debug.h>
#include <list.h>
#include <stdint.h>

/* States in a thread's life cycle. */
enum thread_status {
    THREAD_RUNNING,     /* Running thread. */
    THREAD_READY,       /* Not running but ready to run. */
    THREAD_BLOCKED,     /* Waiting for an event to trigger. */
    THREAD_DYING        /* About to be destroyed. */
};

/* Thread identifier type. */
typedef int tid_t;
#define TID_ERROR ((tid_t) -1)

/* Thread priorities. */
#define PRI_MIN 0
#define PRI_DEFAULT 31
#define PRI_MAX 63

/* A kernel thread or user process. */
struct thread {
    tid_t tid;
    enum thread_status status;
    char name[16];
    uint8_t *stack;
    int priority;
    
    /* Priority Donation Additions */
    int base_priority;
    struct list locks_held;
    struct lock *lock_waiting_for;

    /* Shared between thread.c and synch.c. */
    struct list_elem elem;
    struct list_elem allelem;
    
    /* Used for thread_sleep */
    int64_t wakeup_tick;

#ifdef USERPROG
    /* Owned by userprog/process.c. */
    uint32_t *pagedir;
#endif

    /* Owned by thread.c. */
    unsigned magic;
};

/* If false (default), use round-robin scheduler. */
extern bool thread_mlfqs;

void thread_init(void);
void thread_start(void);

void thread_tick(void);
void thread_print_stats(void);

typedef void thread_func(void *aux);
tid_t thread_create(const char *name, int priority, thread_func *, void *);

void thread_block(void);
void thread_unblock(struct thread *);

struct thread *thread_current(void);
tid_t thread_tid(void);
const char *thread_name(void);

void thread_exit(void) NO_RETURN;
void thread_yield(void);

int thread_get_priority(void);
void thread_set_priority(int);

int thread_get_nice(void);
void thread_set_nice(int);
int thread_get_recent_cpu(void);
int thread_get_load_avg(void);

/* ADDED: Declaration for thread_foreach */
typedef void thread_action_func (struct thread *t, void *aux);
void thread_foreach (thread_action_func *, void *);

/* Priority scheduling helper functions */
bool thread_compare_priority(const struct list_elem *a, const struct list_elem *b, void *aux);
void thread_yield_if_not_highest(void);
void thread_update_priority(struct thread *t);
void thread_donate_priority(struct thread *t);

#endif /* threads/thread.h */
