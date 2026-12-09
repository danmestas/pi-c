Amalgamations from libfossil check-in 388104b6f3 (full hash 388104b6f3f59adb6fe5ab12226d389bdf20dc5e83bb2572ea5ee1a4ef728ebd), with the SQLite
3.55.0 (7b0be56e725023da0bb065c89175949b4aba32e768e2a8d5ceaa006371aa8a51) they are built against and its shell.c from the same check-in.
Vendored 2026-12-05. Update them only with
`sh tools/vendor-libfossil.sh [CUT_DIR]` (each new libfossil cut, then the suite and Fil-C);
do not edit them. libfossil is BSD-2-Clause (see LICENSE); SQLite is public
domain.

sql-ext-int merges onto trunk (through 8d23575b5f): cowoco, onefile, anypipe
(caller-supplied sync channels), sqlext-malloc64, and fossilsql (SQLite
extension views fsl_wiki_pages, fsl_tags, fsl_technotes and fsl_tickets;
fsl_repos.view_suffix; FSL_RC_* prefixes on all extension errors; conflicts and
pending merges in fsl_status(); ticket field checks against the repository's own
ticket tables; remembered remote URLs in fsl_clone() and fsl_sync(); and
same-millisecond wiki version ordering). Build defines are unchanged:
-DHAVE_LIBFOSSIL_CONFIG_H -DWITHOUT_ICONV (README of the source build).

shell.c is SQLite's command-line shell, generated from the same SQLite check-in
(7b0be56e72) as sqlite3.c; the libfossil build output ships it, and its
make-build.sh fails a cut whose shell and sqlite3.c source ids differ. pic
builds build/pic/sqlite3 from it (with -DSQLITE_HAVE_ZLIB for sqlar_uncompress),
so the tests never depend on a sqlite3 command on the host.
