/* The ACP stdio transport on a host (acp_stdio.c), for the composition root to register with
 * pic_acp_pipe_register; a build without processes leaves it out and refuses stdio harnesses. */
#ifndef PIC_ACP_STDIO_H
#define PIC_ACP_STDIO_H

#include "acp_wire.h"

extern const pic_acp_pipe_ops pic_acp_host_pipes;

#endif
