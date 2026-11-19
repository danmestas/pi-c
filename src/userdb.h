/* pic's user database, ~/.pic/pic.sqlite (userdb.c): every piece of
 * user-level state pic keeps, in picu_ tables, shared by every pic process
 * (WAL, a busy timeout). The legacy ~/.pic/settings.json and
 * ~/.pic/models-store.json are imported on first open, then deleted. */
#ifndef PIC_USERDB_H
#define PIC_USERDB_H

#include <stddef.h>

#include "sqlite3.h"

/* The process's connection (opened on first use, schema and migration
 * done; sqlar functions registered), or NULL with err when there is no
 * home directory or the database cannot be opened. */
sqlite3 *pic_userdb(char *err, size_t errcap);
void pic_userdb_close(void);

/* A setting's value (malloc'd), or NULL when unset. */
char *pic_setting(const char *key);
/* Sets KEY (VALUE NULL removes it). 0 or -1. */
int pic_setting_set(const char *key, const char *value);
/* Calls fn for each setting, by key. */
int pic_settings_each(int (*fn)(void *ctx, const char *key, const char *value), void *ctx);

/* Records that WORKSPACE uses the journal at JOURNAL (now). */
int pic_workspace_touch(const char *workspace, const char *journal);

#endif
