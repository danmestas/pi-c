/* Compile the legacy include separately: only unused-static-function warnings
 * are disabled, because CTX_NO_MAIN leaves unrelated CLI entry points unused.
 * The probe itself is a separate translation unit with all strict warnings. */
#define CTX_NO_MAIN
#include "ctx.c"

#include "context-test.h"

void context_test_initialize(void) {
  if (sqlite3_auto_extension((void (*)(void))fsl_sqlext_init) != SQLITE_OK)
    die("cannot register libfossil for the isolated probe");
  if (cmd_init(NULL) != 0)
    die("cannot initialize isolated ctx");
}

sqlite3 *context_test_open(void) {
  sqlite3 *db = ctx_open();
  if (!open_repo(db, "me"))
    die("cannot open isolated private repository");
  return db;
}

void context_test_shutdown(void) {
  if (!sqlite3_cancel_auto_extension((void (*)(void))fsl_sqlext_init))
    die("cannot unregister isolated extension");
  if (sqlite3_shutdown() != SQLITE_OK)
    die("cannot shut down isolated SQLite");
}
