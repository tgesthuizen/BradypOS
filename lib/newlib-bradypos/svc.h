/* Internal: BradypOS service discovery for standard C programs. */
#ifndef BRADYPOS_NEWLIB_SVC_H
#define BRADYPOS_NEWLIB_SVC_H

#include <l4/thread.h>

/* Look up the thread id of the service registered under the given 4-char
 * name (e.g. "term", "rom\0", "mem\0") via the SERV_GET protocol
 * (include/service.h), asking the pager thread (__utcb.t_pager, i.e.
 * root). Returns L4_NILTHREAD if the service is not registered yet. */
L4_thread_id bradypos_fetch_service(const char *name);

/* Like bradypos_fetch_service, but yields and retries until the service
 * registers (services are registered asynchronously by their providers). */
L4_thread_id bradypos_wait_for_service(const char *name);

#endif
