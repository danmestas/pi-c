/* The web_search tool (websearch.c): a web search through Brave's Search API, as title, URL and
 * snippet text. Registered by the composition root (toolreg.h); on by default, replay-safe, and
 * refused while the offline setting is on. Its key is sealed under the name "brave-search"
 * (pic login brave-search) or read from BRAVE_API_KEY. */
#ifndef PIC_WEBSEARCH_H
#define PIC_WEBSEARCH_H

#include "toolreg.h"

#define PIC_WEBSEARCH_KEY "brave-search"

extern const pic_tool_def pic_websearch_tool;

#endif
