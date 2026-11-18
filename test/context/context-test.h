#ifndef CONTEXT_TEST_H
#define CONTEXT_TEST_H

#include "sqlite3.h"

/* Test-only bridge to the copied CLI's CTX_NO_MAIN seam, not a public ctx API.
 */
void context_test_initialize(void);
sqlite3 *context_test_open(void);
void context_test_shutdown(void);

#endif
