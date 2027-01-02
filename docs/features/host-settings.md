# Settings a host sends

`SetConfigVariable` answers success to `rtx.*` names that nothing here reads, so
that hosts written for other Remix runtimes run. A setting that has no effect is
named in the log, once:

- `OpenRemix setting unknown, it does nothing: <name> = <value>`: no such
  setting here.
- `OpenRemix setting not taken, ...`: the setting exists, but its value is out
  of range or malformed, or it can only be set in a profile.

A host that wants to know beforehand asks `remixapi_QueryConfigVariableEXT(<name>)`:
success if the setting does something here, `FEATURE_UNAVAILABLE` if not.

`remixapi_SetConfigDefaultEXT` reports the same way. Switches may be written
`1`/`0`, `true`/`false` or `True`/`False`.
