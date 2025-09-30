#include "threads/synch.h"
#include <stdio.h>
#include <string.h>
#include "threads/interrupt.h"
#include "threads/thread.h"

/* One semaphore in a list. */
struct semaphore_elem {
    struct list_elem elem;      /* List element. */
    struct semaphore semaphore; /* This semaphore. */
};

/* Helper for priority donation in locks */
bool lock_compare_priority(const struct list_elem *a, const struct list_elem *b, void *aux UNUSED) {
    return list_entry(a, struct lock, elem)->max_priority_waiter < list_entry(b, struct lock, elem)->max_priority_waiter;
}

void sema_init(struct semaphore *sema, unsigned value) {
    ASSERT(sema != NULL);
    sema->value = value;
    list_init(&sema->waiters);
}

void sema_down(struct semaphore *sema) {
    enum intr_level old_level;
    ASSERT(sema != NULL);
    ASSERT(!intr_context());
    old_level = intr_disable();
    while (sema->value == 0) {
        list_insert_ordered(&sema->waiters, &thread_current()->elem, thread_compare_priority, NULL);
        thread_block();
    }
    sema->value--;
    intr_set_level(old_level);
}

bool sema_try_down(struct semaphore *sema) {
    enum intr_level old_level;
    bool success;
    ASSERT(sema != NULL);
    old_level = intr_disable();
    if (sema->value > 0) {
        sema->value--;
        success = true;
    } else {
        success = false;
    }
    intr_set_level(old_level);
    return success;
}

void sema_up(struct semaphore *sema) {
    enum intr_level old_level;
    ASSERT(sema != NULL);
    old_level = intr_disable();
    if (!list_empty(&sema->waiters)) {
        thread_unblock(list_entry(list_pop_front(&sema->waiters), struct thread, elem));
    }
    sema->value++;
    thread_yield_if_not_highest();
    intr_set_level(old_level);
}

void lock_init(struct lock *lock) {
    ASSERT(lock != NULL);
    lock->holder = NULL;
    sema_init(&lock->semaphore, 1);
    lock->max_priority_waiter = -1;
}

void lock_acquire(struct lock *lock) {
    ASSERT(lock != NULL);
    ASSERT(!intr_context());
    ASSERT(!lock_held_by_current_thread(lock));

    enum intr_level old_level = intr_disable();
    struct thread *cur = thread_current();

    if (lock->holder != NULL) {
        if (cur->priority > lock->max_priority_waiter) {
            lock->max_priority_waiter = cur->priority;
        }
        cur->lock_waiting_for = lock;
        thread_donate_priority(lock->holder);
    }
    intr_set_level(old_level);

    sema_down(&lock->semaphore);

    old_level = intr_disable();
    lock->holder = cur;
    cur->lock_waiting_for = NULL;
    list_push_back(&cur->locks_held, &lock->elem);
    intr_set_level(old_level);
}

void lock_release(struct lock *lock) {
    ASSERT(lock != NULL);
    ASSERT(lock_held_by_current_thread(lock));
    
    enum intr_level old_level = intr_disable();
    list_remove(&lock->elem);
    lock->holder = NULL;
    thread_update_priority(thread_current());
    intr_set_level(old_level);

    sema_up(&lock->semaphore);
}

bool lock_held_by_current_thread(const struct lock *lock) {
    return lock != NULL && lock->holder == thread_current();
}

void cond_init(struct condition *cond) {
    ASSERT(cond != NULL);
    list_init(&cond->waiters);
}

void cond_wait(struct condition *cond, struct lock *lock) {
    struct semaphore_elem waiter;
    ASSERT(cond != NULL);
    ASSERT(lock != NULL);
    ASSERT(!intr_context());
    ASSERT(lock_held_by_current_thread(lock));

    sema_init(&waiter.semaphore, 0);
    list_insert_ordered(&cond->waiters, &waiter.elem, thread_compare_priority, NULL);
    lock_release(lock);
    sema_down(&waiter.semaphore);
    lock_acquire(lock);
}

void cond_signal(struct condition *cond, struct lock *lock UNUSED) {
    ASSERT(cond != NULL);
    ASSERT(lock != NULL);
    ASSERT(!intr_context());
    ASSERT(lock_held_by_current_thread(lock));

    if (!list_empty(&cond->waiters)) {
        sema_up(&list_entry(list_pop_front(&cond->waiters), struct semaphore_elem, elem)->semaphore);
    }
}

void cond_broadcast(struct condition *cond, struct lock *lock) {
    ASSERT(cond != NULL);
    ASSERT(lock != NULL);
    ASSERT(lock_held_by_current_thread(lock));
    while (!list_empty(&cond->waiters)) {
        cond_signal(cond, lock);
    }
}
