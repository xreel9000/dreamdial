/* SPDX-License-Identifier: MPL-2.0 */
/* net.h - talk to the DreamDial GUI server (dreamdial_gui.py) on 127.0.0.1.
 * Plain sockets and threads; builds on Linux and on Windows (Winsock, XP+). */
#ifndef DREAMDIAL_NET_H
#define DREAMDIAL_NET_H

void net_init(int port, const char *token);

/* Blocking request. Returns the response body (malloc'd, caller frees) or NULL. */
char *http_request(const char *method, const char *path, const char *json_body);

/* Messages for the GUI thread: worker threads push, the GUI drains with a timer. */
void queue_push(char *msg);          /* takes ownership of a malloc'd string */
char *queue_pop(void);               /* NULL when empty; caller frees */

/* Background thread that keeps /events open and queues each event's JSON.
 * Queues {"type":"_gone"} when the server has been unreachable for a few seconds. */
void events_start(void);

/* Run fn(arg) on a new detached thread. */
void run_thread(void (*fn)(void *), void *arg);

void sleep_ms(int ms);

#endif
