// SPDX-License-Identifier: MIT
//
// Copyright (C) 2025-2026 Antonio Niño Díaz

#ifndef __ARCH_SYS_ARCH_H__
#define __ARCH_SYS_ARCH_H__

#include <stdint.h>

#include <nds.h>

typedef uint8_t sys_prot_t; // Enough to store the old value of IME
typedef uint32_t sys_mbox_t;
typedef cothread_t sys_thread_t;

typedef struct
{
    cosema_t sem;
    bool valid;
}
sys_sem_t;

typedef struct
{
    comutex_t mutex;
    bool valid;
}
sys_mutex_t;

void sys_mark_tcpip_thread(void);
#define LWIP_MARK_TCPIP_THREAD()   sys_mark_tcpip_thread()

void sys_lock_tcpip_core(void);
#define LOCK_TCPIP_CORE()          sys_lock_tcpip_core()
void sys_unlock_tcpip_core(void);
#define UNLOCK_TCPIP_CORE()        sys_unlock_tcpip_core()

#endif // __ARCH_SYS_ARCH_H__
