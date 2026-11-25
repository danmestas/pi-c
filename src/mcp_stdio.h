/* The MCP stdio transport on a host (mcp_stdio.c), for the composition root to register with
 * pic_mcp_pipe_register; a build without processes leaves it out and refuses stdio servers. */
#ifndef PIC_MCP_STDIO_H
#define PIC_MCP_STDIO_H

#include "mcp_wire.h"

extern const pic_mcp_pipe_ops pic_mcp_host_pipes;

#endif
