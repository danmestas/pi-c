# The settings panel

Status: approved 2026-11-23; landing 1 (the settings list in core), landing 2 (the panel, docked above the footer) and landing 3 (the box in fullscreen, rows written then cleared) built.

Tier: core for the settings list (`settings.c`) and its commands (`get_settings`, the checked
`set_setting`, `pic settings`); client for the panel (`tui/panel.c`) and the renderer's box. Clock:
pi for the list (most keys are Pi's), taste for the panel. Record: none new; values stay in
`picu_setting` in `~/.pic/pic.sqlite`. Default: on.

## The decisions

1. One settings list in core feeds the terminal's panel, `pic settings`, RPC and the phone. Each
   row has the stored key (and the field inside it, for `compaction` and `branchSummary`), a
   group, a name, a kind (a choice, a whole number in a range, checked text, or a picker), the
   default, a description and when a change applies.
2. Core refuses a value the list does not allow, in `set_setting` and `pic settings` alike, with a
   message naming what it takes. Keys the list does not know (per-model thinking levels, active
   keys, Pi's own) pass as before. A field is reached by its dotted name
   (`compaction.reserveTokens`) and written inside its object as JSON of the type its readers take.
3. `get_settings` answers every row with its stored and effective value and whether the stored one
   is allowed; a bad stored value reads as the default. It carries the database's change counter
   (`PRAGMA data_version` plus this process's own writes); with `since` it answers `unchanged`.
4. Left out of the list on purpose: `lastModel` (pic writes it), per-model thinking levels and
   active keys (`/thinking` and `/key` own them), `compaction.modelOverrides` and `retry`
   (objects), `lapseHoldout` and `branchSummary.reserveTokens` (measurement knobs). All stay in
   `pic settings`.
5. The panel opens over anything, a running reply included, with `/settings`, `/config` or the
   rebindable action `app.settings.open` (F2), and closes without touching what was under it.
   It floats in fullscreen at 64 columns by 14 rows of conversation or more, sits above the footer
   otherwise, and shrinks to one line in a tiny window.

## Locked in

The fields `get_settings` returns, once the phone reads them; that core refuses bad values; the
action name `app.settings.open`. The box's look and size rules, the key and which settings are
listed are cheap to change.
