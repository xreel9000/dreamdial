/* SPDX-License-Identifier: MPL-2.0 */
/* lwipopts.h - lwIP settings for dreamdial-core.
 * lwIP runs single-threaded (NO_SYS): the core's event loop feeds it line
 * bytes and calls sys_check_timeouts(). It is used for PPP (server side) and
 * TCP; UDP and ICMP from the Dreamcast are taken by our own NAT code through
 * LWIP_HOOK_IP4_INPUT before lwIP sees them. */
#ifndef DPC_LWIPOPTS_H
#define DPC_LWIPOPTS_H

#include "dpc_hooks.h"

#define NO_SYS                      1
#define SYS_LIGHTWEIGHT_PROT        0
#define LWIP_NETCONN                0
#define LWIP_SOCKET                 0
#define LWIP_TIMERS                 1

#define LWIP_IPV4                   1
#define LWIP_IPV6                   0
#define LWIP_ARP                    0
#define LWIP_ETHERNET               0
#define LWIP_ICMP                   1
#define LWIP_RAW                    0
#define LWIP_DHCP                   0
#define LWIP_AUTOIP                 0
#define LWIP_IGMP                   0
#define LWIP_UDP                    1    /* needed by LWIP_DNS */
#define LWIP_TCP                    1
#define LWIP_DNS                    1    /* only so IPCP can hand out DNS servers */
#define LWIP_SINGLE_NETIF           1
#define IP_FORWARD                  0
#define IP_REASSEMBLY               1
#define IP_FRAG                     0    /* we never send more than the Dreamcast's MRU */

/* memory: pools sized for a few dozen Dreamcast TCP connections */
#define MEM_ALIGNMENT               8
#define MEM_SIZE                    (512 * 1024)
#define MEMP_NUM_PBUF               64
#define PBUF_POOL_SIZE              128
#define MEMP_NUM_TCP_PCB            80
#define MEMP_NUM_TCP_PCB_LISTEN     48
#define MEMP_NUM_TCP_SEG            512
#define MEMP_NUM_UDP_PCB            4
#define MEMP_NUM_REASSDATA          8

/* TCP towards the Dreamcast: modem link, so keep the window modest */
#define TCP_MSS                     1460
#define TCP_WND                     (8 * TCP_MSS)
#define TCP_SND_BUF                 (16 * TCP_MSS)
#define TCP_SND_QUEUELEN            (4 * TCP_SND_BUF / TCP_MSS)
#define TCP_QUEUE_OOSEQ             1
#define LWIP_TCP_KEEPALIVE          1
#define LWIP_CALLBACK_API           1

/* PPP server */
#define PPP_SUPPORT                 1
#define PPPOS_SUPPORT               1
#define PPP_SERVER                  1
#define PPP_IPV4_SUPPORT            1
#define PPP_INPROC_IRQ_SAFE         0
#define PAP_SUPPORT                 1
#define CHAP_SUPPORT                0
#define MSCHAP_SUPPORT              0
#define EAP_SUPPORT                 0
#define CCP_SUPPORT                 0
#define VJ_SUPPORT                  1    /* TCP headers 40 -> ~4 bytes when the client asks (pppd did it too) */
#define LCP_ECHOINTERVAL            10   /* like dreamdial_engine.py's pppd */
#define LCP_MAXECHOFAILS            3
#define PPP_NOTIFY_PHASE            1

#define LWIP_STATS                  0
#define LWIP_NETIF_STATUS_CALLBACK  0
#define LWIP_CHKSUM_ALGORITHM       3
#define LWIP_DONT_PROVIDE_BYTEORDER_FUNCTIONS 1   /* no clash with the OS htons() */

/* our hooks (dpc_hooks.h) */
#define LWIP_HOOK_IP4_INPUT(p, inp)          dpc_hook_ip4_input((p), (inp))
#define LWIP_HOOK_IP4_ACCEPT_ANY(inp)        dpc_hook_accept_any(inp)
#define PPP_AUTH_ACCEPT_ANY(pcb, user, len)  dpc_hook_pap_login((pcb), (user), (len))
#define LWIP_RAND()                          dpc_rand()

#ifdef DPC_LWIP_DEBUG
#define LWIP_DEBUG                  1
#define PPP_DEBUG                   LWIP_DBG_ON
#endif

#endif
