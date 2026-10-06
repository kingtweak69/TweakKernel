#pragma once

#include "tweak/kobject.h"

#define PORT_MSG 64u
#define PORT_Q 4u
#define PORT_REF_MAX 256u
#define PORT_SLOTS 8

/* Kernel message queue. Blocking lives in the thread layer, not here.
 * port_send returns 0, or -1 if the queue is full, or -2 if the arguments are bad.
 * port_recv returns 0 and writes the length, or -1 if empty, or -2 if bad.
 * A port is a KObject: it is signaled while a message is queued. Callers that
 * enqueue must kobj_signal(port_object(id)) so blocked receivers are satisfied.
 */
int port_create(void);
int port_ref(int id);
void port_unref(int id);
int port_send(int id, const void *src, u32 len);
int port_recv(int id, void *dst, u32 cap, u32 *out_len);
KObject *port_object(int id);
/* Inverse of port_object; -1 for anything that is not a live port. */
int port_id_of(const KObject *obj);
u32 port_live_count(void);
