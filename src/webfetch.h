/* The web_fetch tool (webfetch.c): GET a public http or https URL and give the model its text.
 * Registered by the composition root (toolreg.h); on by default, replay-safe (a GET), and refused
 * while the offline setting is on. */
#ifndef PIC_WEBFETCH_H
#define PIC_WEBFETCH_H

#include "toolreg.h"

extern const pic_tool_def pic_webfetch_tool;

#endif
