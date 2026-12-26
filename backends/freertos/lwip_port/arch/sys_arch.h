/*
 * lwIP sys_arch types for FreeRTOS.
 */

#ifndef LWIP_ARCH_SYS_ARCH_H
#define LWIP_ARCH_SYS_ARCH_H

#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "queue.h"

typedef SemaphoreHandle_t sys_sem_t;
typedef SemaphoreHandle_t sys_mutex_t;
typedef QueueHandle_t sys_mbox_t;
typedef TaskHandle_t sys_thread_t;

#ifndef CONFIG_OVE_NET_LWIP_SYS_MBOX_DEPTH
#define CONFIG_OVE_NET_LWIP_SYS_MBOX_DEPTH 32
#endif

#define SYS_MBOX_NULL NULL
#define SYS_SEM_NULL NULL

#endif /* LWIP_ARCH_SYS_ARCH_H */
