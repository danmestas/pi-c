/* Pi's optional read-only tools (search.c): grep, find and ls, as tool registrations the
 * composition root hands the registry (toolreg.h). */
#ifndef PIC_SEARCH_H
#define PIC_SEARCH_H

#include "toolreg.h"

#define PIC_SEARCH_NTOOLS 3
extern const pic_tool_def pic_search_tools[PIC_SEARCH_NTOOLS];

#endif
