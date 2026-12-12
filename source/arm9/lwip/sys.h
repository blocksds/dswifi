// SPDX-License-Identifier: MIT
//
// Copyright (C) 2025-2026 Antonio Niño Díaz

#ifndef LWIP_SYS_H__
#define LWIP_SYS_H__

#ifdef DSWIFI_ENABLE_LWIP

void sys_lock_tcpip_core(void);
void sys_unlock_tcpip_core(void);

#endif // DSWIFI_ENABLE_LWIP

#endif // LWIP_SYS_H__
