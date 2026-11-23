/* Listings (listings.c): the RPC commands that list what a client can pick
 * from, answered through the RPC command registry (rpc.h): Pi's
 * get_available_models, from the model catalog and the models file, and
 * get_commands, the prompt templates and skills. */
#ifndef PIC_LISTINGS_H
#define PIC_LISTINGS_H

#include "rpc.h"

extern const pic_rpc_command pic_models_rpc;
extern const pic_rpc_command pic_commands_rpc;
extern const pic_rpc_command pic_providers_rpc;
extern const pic_rpc_command pic_context_rpc;
extern const pic_rpc_command pic_files_rpc;

#endif
