/* The alpha tool (alpha.c): structural clone search and semantic diff/blame/log over zit
 * repositories (including Layout A MASTs) by running `zit alpha --json`, `zit diff --semantic`,
 * and `zit blame --semantic` through pic_platform's run_program seam. Registered by the
 * composition root (toolreg.h); off by default, read-only, and replay-safe. */
#ifndef PIC_ALPHA_H
#define PIC_ALPHA_H

#include "toolreg.h"

extern const pic_tool_def pic_alpha_tool;

#endif
