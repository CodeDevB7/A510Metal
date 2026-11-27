/* SPDX-License-Identifier: MIT */
#ifndef A510_KNL_DARWIN_H
#define A510_KNL_DARWIN_H

#include "a510_knl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct A510DarwinConn A510DarwinConn;

/* Open AGXAccelerator / IOAcceleratorES with open type 0x4147 ('AG') and probe
 * an admitted 'NTNL' tunnel selector for sandboxed iPadOS processes. */
int a510_knl_darwin_open(A510DarwinConn **out_conn, A510KnlDevice *out_dev);
void a510_knl_darwin_close(A510DarwinConn *conn);

#ifdef __cplusplus
}
#endif

#endif
