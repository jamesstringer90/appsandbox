#pragma once
#include <stdint.h>
#include "api_json.h"

#define ASB_MCP_SESSION_ID_CAPACITY 33
#define ASB_MCP_SESSION_HEADER_CAPACITY 64
#define ASB_MCP_PROTOCOL_HEADER_CAPACITY 32
#define ASB_MCP_ORIGIN_CAPACITY 256
#define ASB_MCP_DEFAULT_MS 60000
#define ASB_MCP_GRACE_MS 5000
#define ASB_MCP_EVENTS_DEFAULT_MS 1000
#define ASB_MCP_EVENTS_MAX_MS 30000
#define ASB_MCP_EVENTS_MAX 64
#define ASB_MCP_SESSIONS_MAX 64
#define ASB_MCP_SESSION_IDLE_SECONDS 1800
#define ASB_MCP_WORKERS_MAX 64

typedef struct AsbMcp AsbMcp;
typedef struct {
    void *context;
    uint64_t (*event_cursor)(void *);
    int (*events)(void *,uint64_t *,unsigned,unsigned,char *);
} AsbMcpEvents;
typedef struct { int status,invalid_body;char *json;char session[ASB_MCP_SESSION_ID_CAPACITY]; } AsbMcpResponse;

int asb_mcp_write_events(char *output,char *const *ring,uint64_t sequence,int stopped,uint64_t *cursor,unsigned limit);
AsbMcp *asb_mcp_create(unsigned port,const char *token,const char *version,const AsbMcpEvents *events);
const ApiJson *asb_mcp_catalog(const AsbMcp *server);
void asb_mcp_destroy(AsbMcp *server);
void asb_mcp_request(AsbMcp *server,const char *method,const char *session,const char *protocol,const char *body,AsbMcpResponse *response);
int asb_mcp_origin_allowed(AsbMcp *server,const char *origin);
int asb_mcp_api_request(unsigned port,const char *token,const char *method,const char *path,const char *body,unsigned timeout,char **response);
