/* SQLite Archive compression as SQL functions (sqlar.c). */
#ifndef PIC_SQLAR_H
#define PIC_SQLAR_H

#include "sqlite3.h"

/* Registers sqlar_compress(X) and sqlar_uncompress(Y, SZ) on db (NULL Y:
 * NULL). 0 or -1. */
int pic_sqlar_register(sqlite3 *db);

#endif
