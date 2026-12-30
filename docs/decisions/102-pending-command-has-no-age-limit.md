# 102 — A pending command has no age limit

**Decided** 2026-12-31, for 1.4.0: keep the behaviour, and document it as a known
limitation. A proper fix needs fss-web first; see *What should replace this*.

## What an aircraft receives when it connects

The newest `assets_assetcommand` row for that asset, however old it is, and even
if an earlier session acknowledged it. `db_asset_command_get` and
`db_asset_commands_get` (`src/server-db.pgc`) select on nothing else, and the
table has no column that says a command is finished.

Redelivery on every connection is deliberate
([68](68-command-redelivery-and-ack-keying.md)): cap-fmu keeps nothing across a
restart, so an aircraft that loses its link or its FMU mid-flight must be told
again. Nobody decided that this should also reach into the *next flight*.

It does. If the last command of a flight was TERM or DISARM, that is the first
thing the aircraft receives the next time it is powered on.

cap-fmu does not catch it. As read on 2026-12-31, it refuses a command only when it
is older than a different one it already holds, and a freshly started FMU holds
none. Terminate then latches until the FMU restarts.

## What operators must do

**After a TERM or DISARM, send the aircraft another command, such as Continue,
before powering it off.** The newest row is then a harmless one.

It has to be done while the aircraft is connected, because fss-web refuses
commands for a disconnected asset. If the aircraft is already off, make it safe on
the ground, power it on, send Continue once it is connected, then restart the FMU
to clear the terminate latch.

With several servers, each has its own database, so check that the command reached
all of them.

## What the server guarantees

A command carries the time it was issued, not the time it was sent, so a receiver
can judge its age. `e2e/test_command_identity.py` pins both this and the delivery
of an old command, so changing either is a visible decision.

## What should replace this

An explicit marker in fss-web that ends a flight or clears a command, which the
server's two reads filter on. It needs an fss-web migration and an entry in
`required_columns[]`, so it cannot ship from this repository alone.

## Alternatives not taken

- **An age limit in the server.** It cannot tell a leftover command from one that is
  still in force. A HOLD or RTL issued longer ago than the limit would be missing
  when an aircraft reconnected mid-flight, which is exactly when it is needed.
- **Not redelivering a command that has a terminal ack.** Decision 68 rejects this:
  an FMU that restarts mid-flight would never hear the command again.
- **Leaving it to the FMU to reject old commands.** It has the same problem as the
  server-side age limit, and also needs a trustworthy clock at boot.
