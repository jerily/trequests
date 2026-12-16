/**
 * Copyright Jerily LTD. All Rights Reserved.
 * SPDX-License-Identifier: MIT.
 */
#ifndef TREQUESTS_TREQWEBSOCKET_H
#define TREQUESTS_TREQWEBSOCKET_H

#include "common.h"

Tcl_ObjCmdProc treq_WebSocketCmd;
#ifdef TREQUESTS_HAS_CURL_WS
void treq_WebSocketSessionClear(treq_SessionType *session);
#endif

#endif
