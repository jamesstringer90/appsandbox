#pragma once
#include <winsock2.h>

/* Connect to one service on a specific HCS runtime. Caller owns the socket. */
SOCKET connect_hv_service(const GUID *runtime, const GUID *service, int timeout_ms);
