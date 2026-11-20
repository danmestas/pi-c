Amalgamations from libfossil check-in a88df0d594 (branch `sql-ext-int`, full hash
in CHECKIN of the source build), with the SQLite 3.55.0 they are built against.
Vendored 2026-11-19; same files as suit's vendor/libfossil. Replace these files to
update; do not edit them. libfossil is BSD-2-Clause (see LICENSE); SQLite is public
domain.

sql-ext-int merges onto trunk (through 7408b4185c): cowoco, onefile, backlinks,
and the anypipe caller-supplied sync channel API. Build defines are unchanged:
-DHAVE_LIBFOSSIL_CONFIG_H -DWITHOUT_ICONV (README of the source build).
