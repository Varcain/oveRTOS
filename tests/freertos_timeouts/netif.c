/* Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "ove/ove.h"
#include "ove_netif_internal.h"
#include <lwip/tcpip.h>
#include <lwip/dhcp.h>
#include <lwip/dns.h>
#include <stdlib.h>
#include <string.h>

void check_core_locked(void);
void dns_startup_cases(void);
struct netif *netif_default;
static unsigned inits, adds, tasks, starts;
static bool up, dhcp;
static ove_netif_t rival;
static int nested;
static tcpip_init_done_fn ready;
static void *context;

void tcpip_init(tcpip_init_done_fn fn, void *arg)
{
	++inits;
	ready = fn;
	context = arg;
}
void vTaskDelay(TickType_t ticks)
{
	if (inits == 1)
		nested = ove_netif_up(rival, NULL);
	dns_startup_cases();
	ready(context);
}
void vTaskDelete(TaskHandle_t task)
{
	abort();
}
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t size, void *arg,
		       UBaseType_t priority, TaskHandle_t *out)
{
	return ++tasks == 1 ? pdFALSE : pdPASS;
}
TaskHandle_t xTaskCreateStatic(TaskFunction_t fn, const char *name, uint32_t size, void *arg,
			       UBaseType_t priority, StackType_t *stack, StaticTask_t *task)
{
#ifdef CONFIG_OVE_ZERO_HEAP
	TaskHandle_t pool_task(StaticTask_t *, StackType_t *);
	if (name && strcmp(name, "worker") == 0)
		return pool_task(task, stack);
#endif
	return ++tasks == 1 ? NULL : xTaskGetCurrentTaskHandle();
}
err_t ethernet_input(struct pbuf *p, struct netif *n)
{
	return ERR_OK;
}
err_t tcpip_inpkt(struct pbuf *p, struct netif *n, netif_input_fn input)
{
	return ERR_OK;
}
err_t tcpip_input(struct pbuf *p, struct netif *n)
{
	return ERR_OK;
}
void dns_setserver(u8_t i, const ip_addr_t *a)
{
	check_core_locked();
}
void netif_set_default(struct netif *n)
{
	check_core_locked();
	netif_default = n;
}
void netif_set_up(struct netif *n)
{
	check_core_locked();
	n->flags |= NETIF_FLAG_UP;
	up = true;
}
void netif_set_down(struct netif *n)
{
	check_core_locked();
	n->flags &= ~NETIF_FLAG_UP;
	up = false;
}
void netif_set_addr(struct netif *n, const ip4_addr_t *ip, const ip4_addr_t *mask,
		    const ip4_addr_t *gw)
{
	check_core_locked();
	n->ip_addr = *ip;
	n->netmask = *mask;
	n->gw = *gw;
}
struct netif *netif_add(struct netif *n, const ip4_addr_t *ip, const ip4_addr_t *mask,
			const ip4_addr_t *gw, void *state, netif_init_fn init, netif_input_fn input)
{
	check_core_locked();
	return ++adds == 1 ? NULL : n;
}
err_t dhcp_start(struct netif *n)
{
	check_core_locked();
	dhcp = ++starts > 1;
	return dhcp ? ERR_OK : ERR_MEM;
}
void dhcp_release_and_stop(struct netif *n)
{
	check_core_locked();
	dhcp = false;
}
void netif_cases(void (*check)(bool, const char *), const unsigned *takes)
{
	struct netif poison = {0};
	ove_netif_storage_t a = {.lwip_netif = &poison}, b = a;
	ove_netif_t owner;
	ove_netif_config_t cfg = {.use_dhcp = true};
	ove_sockaddr_t ip, gateway, mask;
	unsigned before = *takes, flags;
	check(ove_netif_get_default_addr(&ip, NULL, NULL) != OVE_OK && *takes == before,
	      "no core lock before TCP/IP startup");
	check(!ove_netif_init(&owner, &a) && !ove_netif_init(&rival, &b), "initialize netifs");
	check(!a.lwip_netif && !b.lwip_netif, "initialization clears stale attachment");
	check(ove_netif_up(owner, NULL) != OVE_OK && !a.lwip_netif, "registration failure");
	check(nested == OVE_ERR_BUSY && inits == 1, "exclusive bootstrap");
	check(ove_netif_get_default_addr(&ip, NULL, NULL) != OVE_OK, "no registered default");
	check(ove_netif_up(owner, NULL) == OVE_ERR_NO_MEMORY && !a.lwip_netif && !up,
	      "RX creation failure");
	check(ove_netif_get_default_addr(&ip, NULL, NULL) != OVE_OK, "RX failure hides default");
	check(ove_netif_up(owner, &cfg) == OVE_ERR_NO_MEMORY && !a.lwip_netif && !up,
	      "DHCP failure");
	check(ove_netif_get_default_addr(&ip, NULL, NULL) != OVE_OK, "DHCP failure hides default");
	check(!ove_netif_up(owner, &cfg) && dhcp && up, "retry succeeds");
	check(ove_netif_up(rival, NULL) == OVE_ERR_BUSY, "reject competing owner");
	ove_netif_down(rival);
	ove_netif_deinit(rival);
	check(up && ove_netif_up(owner, NULL) == OVE_ERR_BUSY, "loser cannot release claim");
	ove_netif_storage_t moved = a;
	a = (ove_netif_storage_t){0};
	ove_netif_deinit(&moved);
	check(up && dhcp, "deinit leaves connectivity intact");
	if (netif_default)
		IP4_ADDR(&netif_default->ip_addr, 192, 0, 2, 1);
	before = *takes;
	check(!ove_netif_get_default_addr(&ip, NULL, NULL) && ip.family == OVE_AF_INET &&
		      ip.addr[0] == 192 && *takes == before + 1,
	      "locked default lookup sees lease after owner release");
	check(ove_netif_get_addr(NULL, &ip, NULL, NULL) == OVE_ERR_INVALID_PARAM,
	      "explicit lookup still requires a handle");
	cfg = (ove_netif_config_t){.static_ip.addr = {10, 0, 0, 2},
				   .gateway.addr = {10, 0, 0, 1},
				   .netmask.addr = {255, 255, 255, 0}};
	check(!ove_netif_init(&rival, &b) && !ove_netif_up(rival, &cfg) && !dhcp,
	      "replace DHCP with static address");
	check(!ove_netif_get_default_addr(&ip, &gateway, &mask) && ip.addr[0] == 10 &&
		      ip.addr[3] == 2 && gateway.addr[3] == 1 && mask.addr[2] == 255,
	      "default lookup follows reconfiguration");
	before = *takes;
	uint8_t mac[6];
	check(!ove_netif_get_addr(rival, &ip, NULL, NULL) && ip.addr[0] == 10, "new IP");
	check(!ove_netif_get_hwaddr(rival, mac) && !ove_netif_get_flags(rival, &flags) &&
		      *takes == before + 3,
	      "locked getters");
	check(!ove_netif_set_up(rival, 0) && !up && ove_netif_up(rival, NULL) == OVE_ERR_BUSY,
	      "administrative down retains ownership");
	check(ove_netif_get_default_addr(&ip, NULL, NULL) != OVE_OK, "down hides default");
	ove_netif_down(rival);
#ifndef CONFIG_OVE_ZERO_HEAP
	check(!ove_netif_create(&owner) && !ove_netif_up(owner, NULL), "heap attachment");
	ove_netif_destroy(owner);
	check(up, "destroy leaves interface up");
#endif
	check(!ove_netif_up(rival, NULL), "reuse after owner release");
	ove_netif_down(rival);
	ove_netif_deinit(rival);
	check(!up && adds == 2 && tasks == 2, "one successful registration and RX creation");
}
