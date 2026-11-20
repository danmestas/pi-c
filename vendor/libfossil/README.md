Amalgamations from libfossil check-in b176dffe8c (branch `sql-ext-int`, full hash
in CHECKIN of the source build), with the SQLite 3.55.0 they are built against.
Vendored 2026-11-20 (suit vendored the earlier a88df0d594). Replace these files to
update; do not edit them. libfossil is BSD-2-Clause (see LICENSE); SQLite is public
domain.

sql-ext-int merges onto trunk (through 7408b4185c): cowoco, onefile, backlinks,
and the anypipe caller-supplied sync channel API, plus push-unclustered
129b52a911: every push round sends igot cards for unclustered artifacts, as
fossil(1)'s send_unclustered() does, so a check-in pushed to one peer reaches a second. Build defines are unchanged:
-DHAVE_LIBFOSSIL_CONFIG_H -DWITHOUT_ICONV (README of the source build).

shell.c is SQLite's command-line shell, generated from the same SQLite check-in
(7b0be56e72) as sqlite3.c; the libfossil build output ships it, and its
make-build.sh fails a cut whose shell and sqlite3.c source ids differ. pic
builds build/pic/sqlite3 from it (with -DSQLITE_HAVE_ZLIB for sqlar_uncompress),
so the tests never depend on a sqlite3 command on the host.
