// SPDX-License-Identifier: MIT
//
// Copyright (C) 2025-2026 Antonio Niño Díaz

#ifdef DSWIFI_ENABLE_LWIP

#include <nds.h>

#include "lwip/sys.h"
#include "lwip/tcpip.h"

#include "arm9/ipc.h"
#include "arm9/lwip/lwip_nds.h"
#include "arm9/wifi_arm9.h"

sys_thread_t sys_thread_new(const char *name, lwip_thread_fn thread, void *arg,
                            int stacksize, int prio)
{
    if (prio > 127)
        prio = 127;
    else if (prio < -128)
        prio = -128;

    cothread_t ret = cothread_create_priority((cothread_entrypoint_t)(void *)thread, arg,
                                              stacksize, prio, COTHREAD_DETACHED);
    if (ret == -1)
        libndsCrash(name);

    return ret;
}

void sys_init(void)
{
    // Nothing to do
}

u32_t sys_now(void)
{
    return systemCounterTicksToMsec(systemCounterGetTicks());
}

// ============================================================================

sys_prot_t sys_arch_protect(void)
{
    return enterCriticalSection();
}

void sys_arch_unprotect(sys_prot_t pval)
{
    leaveCriticalSection(pval);
}

// ============================================================================

#define MBOX_NUMBER 10
#define MBOX_MAGIC  0xB10C4500 // Leave the low byte empty to fit an index

typedef struct
{
    size_t size;
    size_t in_ptr, out_ptr;
    uintptr_t arr[]; // Each entry in the array is a pointer
}
sys_mbox_internal;

static sys_mbox_internal *dswifi_mbox[MBOX_NUMBER];

err_t sys_mbox_new(sys_mbox_t *mbox, int size)
{
    if ((mbox == NULL) || (size == 0))
        return ERR_MEM;

    sys_mbox_internal *m = malloc(sizeof(sys_mbox_internal) + sizeof(uintptr_t) * size);
    if (m == NULL)
    {
        *mbox = 0;
        return ERR_MEM;
    }

    uint32_t old_cpsr = cpsrCriticalSectionStart();

    int chosen = -1;
    for (int i = 0; i < MBOX_NUMBER; i++)
    {
        if (dswifi_mbox[i] == NULL)
        {
            chosen = i;
            break;
        }
    }
    if (chosen == -1)
    {
        free(m);
        cpsrCriticalSectionEnd(old_cpsr);
        return ERR_MEM;
    }

    dswifi_mbox[chosen] = m;

    m->size = size;
    m->in_ptr = 0;
    m->out_ptr = 0;

    *mbox = MBOX_MAGIC | chosen;

    cpsrCriticalSectionEnd(old_cpsr);

    return ERR_OK;
}

static sys_mbox_internal *get_mbox(sys_mbox_t value)
{
    unsigned int index = value & 0xFF;
    unsigned int magic = value & 0xFFFFFF00;

    if (magic != MBOX_MAGIC)
        return NULL;

    if (index >= MBOX_NUMBER)
        return NULL;

    return dswifi_mbox[index];
}

err_t sys_mbox_trypost(sys_mbox_t *mbox, void *msg)
{
    err_t ret = ERR_OK;

    uint32_t old_cpsr = cpsrCriticalSectionStart();

    sys_mbox_internal *m = get_mbox(*mbox);

    if (m == NULL)
    {
        ret = ERR_VAL;
    }
    else
    {
        size_t next_in_ptr = m->in_ptr + 1;
        if (next_in_ptr == m->size)
            next_in_ptr = 0;

        if (next_in_ptr == m->out_ptr)
        {
            ret = ERR_MEM;
        }
        else
        {
            m->arr[m->in_ptr] = (uintptr_t)msg;
            m->in_ptr = next_in_ptr;
        }
    }

    // Wake up all threads using this mailbox, even if we fail to add a new
    // entry to the mailbox.
    cothread_send_signal((uintptr_t)mbox);

    cpsrCriticalSectionEnd(old_cpsr);

    return ret;
}

err_t sys_mbox_trypost_fromisr(sys_mbox_t *mbox, void *msg)
{
    return sys_mbox_trypost(mbox, msg);
}

void sys_mbox_post(sys_mbox_t *mbox, void *msg)
{
    uint32_t old_cpsr = cpsrCriticalSectionStart();

    while (1)
    {
        err_t err = sys_mbox_trypost(mbox, msg);
        if (err == ERR_OK)
            break;

        // If this happens, the mailbox is invalid. We have lost this message
        if (err == ERR_VAL)
            break;

        // sys_mbox_trypost() sends a signal to wake up all threads using this
        // mailbox. Go to sleep until one of them wakes us up and we can try to
        // post the message again.
        cothread_yield_signal((uintptr_t)mbox);
    }

    cpsrCriticalSectionEnd(old_cpsr);
}

u32_t sys_arch_mbox_tryfetch(sys_mbox_t *mbox, void **msg)
{
    u32_t ret = 0;

    uint32_t old_cpsr = cpsrCriticalSectionStart();

    sys_mbox_internal *m = get_mbox(*mbox);

    if (m == NULL)
    {
        ret = SYS_MBOX_EMPTY;
    }
    else
    {
        if (m->in_ptr == m->out_ptr)
        {
            ret = SYS_MBOX_EMPTY;
        }
        else
        {
            size_t next_out_ptr = m->out_ptr + 1;
            if (next_out_ptr == m->size)
                next_out_ptr = 0;

            // "msg" can be NULL. In that case, drop the message
            if (msg)
                *msg = (void *)m->arr[m->out_ptr];

            m->out_ptr = next_out_ptr;
        }
    }

    // Wake up all threads using this mailbox even if the mailbox was empty.
    cothread_send_signal((uintptr_t)mbox);

    cpsrCriticalSectionEnd(old_cpsr);

    return ret;
}

u32_t sys_arch_mbox_fetch(sys_mbox_t *mbox, void **msg, u32_t timeout)
{
    bool success = false;

    if (timeout == 0)
    {
        uint32_t old_cpsr = cpsrCriticalSectionStart();

        // A timeout of 0 means "no timeout"
        while (1)
        {
            err_t err = sys_arch_mbox_tryfetch(mbox, msg);
            if ((unsigned long)err != SYS_MBOX_EMPTY)
                break;

            cothread_yield_signal((uintptr_t)mbox);
        }

        cpsrCriticalSectionEnd(old_cpsr);

        success = true;
    }
    else
    {
        uint32_t old_cpsr = cpsrCriticalSectionStart();

        err_t err = sys_arch_mbox_tryfetch(mbox, msg);
        if ((unsigned long)err != SYS_MBOX_EMPTY)
        {
            success = true;
        }
        else
        {
            // Use the same signal ID that other mailbox functions use so that
            // this thread wakes up if either the timeout finishes or the
            // mailbox has a message.
            const uint32_t signal_id = (uintptr_t)mbox;

            system_counter_task_t task;
            systemCounterTaskNewSendSignal(&task, signal_id,
                                           systemCounterMsecsToTicks(timeout));

            while (1)
            {
                // Wait for either a timeout or a release signal from the
                // semaphore
                cothread_yield_signal(signal_id);

                err = sys_arch_mbox_tryfetch(mbox, msg);
                if ((unsigned long)err != SYS_MBOX_EMPTY)
                {
                    systemCounterTaskRemove(&task);
                    success = true;
                    break;
                }

                // If we couldn't acquire the semaphore, and the task is no longer
                // active, we have timed out.
                if (!systemCounterTaskIsActive(&task))
                    break;
            }
        }

        cpsrCriticalSectionEnd(old_cpsr);
    }

    if (success)
        return 0;
    else
        return SYS_ARCH_TIMEOUT;
}

void sys_mbox_free(sys_mbox_t *mbox)
{
    uint32_t old_cpsr = cpsrCriticalSectionStart();

    unsigned int index = *mbox & 0xFF;
    unsigned int magic = *mbox & 0xFFFFFF00;

    if ((magic != MBOX_MAGIC) || (index >= MBOX_NUMBER))
        libndsCrash("mbox free invalid");

    if (dswifi_mbox[index] == NULL)
        libndsCrash("mbox free empty");

    free(dswifi_mbox[index]);
    dswifi_mbox[index] = NULL;
    *mbox = 0; // Invalidate handle

    cpsrCriticalSectionEnd(old_cpsr);
}

int sys_mbox_valid(sys_mbox_t *mbox)
{
    if (mbox == NULL)
        return 0;

    sys_mbox_internal *m = get_mbox(*mbox);
    if (m == NULL)
        return 0;

    return 1;
}

void sys_mbox_set_invalid(sys_mbox_t *mbox)
{
    // Do nothing, sys_mbox_free() is always called before this function.
    (void)mbox;
}

// ============================================================================

err_t sys_mutex_new(sys_mutex_t *mutex)
{
    assert(mutex);

    if (comutex_init(&(mutex->mutex)))
    {
        mutex->valid = true;
        return ERR_OK;
    }

    mutex->valid = false;
    return ERR_MEM;
}

void sys_mutex_lock(sys_mutex_t *mutex)
{
    assert(mutex);

    comutex_acquire(&(mutex->mutex));
}

void sys_mutex_unlock(sys_mutex_t *mutex)
{
    assert(mutex);

    comutex_release(&(mutex->mutex));
}

void sys_mutex_free(sys_mutex_t *mutex)
{
    assert(mutex);

    mutex->valid = false;
}

int sys_mutex_valid(sys_mutex_t *mutex)
{
    if (mutex == NULL)
        return 0;

    if (mutex->valid)
        return 1;
    else
        return 0;
}

void sys_mutex_set_invalid(sys_mutex_t *mutex)
{
    assert(mutex);

    mutex->valid = false;
}

// ============================================================================

err_t sys_sem_new(sys_sem_t *sem, u8_t count)
{
    assert(sem);

    if (cosema_init(&(sem->sem), count))
    {
        sem->valid = true;
        return ERR_OK;
    }

    sem->valid = false;
    return ERR_MEM;
}

void sys_sem_signal(sys_sem_t *sem)
{
    assert(sem);

    cosema_signal(&(sem->sem));
}

u32_t sys_arch_sem_wait(sys_sem_t *sem, u32_t timeout)
{
    assert(sem);

    // The timeout is provided in milliseconds, but we need to use microseconds.
    // Note: A timeout of 0 ms means that it should never time out, but
    // cosema_wait_timeout() already works that way, so we don't need to do
    // anything special here.
    bool success = cosema_wait_timeout(&(sem->sem), timeout * 1000);
    if (!success)
        return SYS_ARCH_TIMEOUT;

    // Return anything other than SYS_ARCH_TIMEOUT on success
    return 0;
}

void sys_sem_free(sys_sem_t *sem)
{
    assert(sem);

    sem->valid = false;
}

int sys_sem_valid(sys_sem_t *sem)
{
    if (sem == NULL)
        return 0;

    if (sem->valid)
        return 1;
    else
        return 0;
}

void sys_sem_set_invalid(sys_sem_t *sem)
{
    assert(sem);

    sem->valid = false;
}

// ============================================================================

static thread_local sys_sem_t lwip_netconn_semaphore;

sys_sem_t *dswifi_lwip_netconn_thread_sem_get(void)
{
    return &lwip_netconn_semaphore;
}

void dswifi_lwip_netconn_thread_sem_alloc(void)
{
    sys_sem_new(&lwip_netconn_semaphore, 0);
}

void dswifi_lwip_netconn_thread_sem_free(void)
{
    sys_sem_free(&lwip_netconn_semaphore);
}

// ============================================================================

static cothread_t lwip_core_lock_holder_thread_id;

void sys_lock_tcpip_core(void)
{
    sys_mutex_lock(&lock_tcpip_core);
    lwip_core_lock_holder_thread_id = cothread_get_current();
}

void sys_unlock_tcpip_core(void)
{
    lwip_core_lock_holder_thread_id = 0;
    sys_mutex_unlock(&lock_tcpip_core);
}

static cothread_t lwip_tcpip_thread_id;

void sys_mark_tcpip_thread(void)
{
    lwip_tcpip_thread_id = cothread_get_current();
}

void sys_check_core_locking(void)
{
    // Make sure we aren't in an interrupt context
    if ((getCPSR() & CPSR_MODE_MASK) != CPSR_MODE_SYSTEM)
        libndsCrash("Locking core from IRQ");

    // Only check the lock if the TCP/IP thread is running
    if (lwip_tcpip_thread_id != 0)
    {
        if (lwip_core_lock_holder_thread_id == 0)
            libndsCrash("Core lock empty");

        // Check that the current thread is the one that owns the core lock
        cothread_t current_thread_id = cothread_get_current();

        if (current_thread_id != lwip_core_lock_holder_thread_id)
            libndsCrash("Core lock not acquired");
    }
}

#endif // DSWIFI_ENABLE_LWIP
