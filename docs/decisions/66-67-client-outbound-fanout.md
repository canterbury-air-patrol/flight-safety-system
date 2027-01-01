# 66/67 — the client fans out through per-server workers, and prunes what it learns

**Decided** 2026-07-26. Shipped in 1.3.0. Config fields `learned_server_expiry_ms` and
`max_learned_servers` in the client JSON; defaults
`default_learned_server_expiry_ms` (60 s) and `default_max_learned_servers`
(16) in `src/fss-client-ssl.hpp`. Broke the ABI of `libfss-client-ssl`; all
four sonames bumped in lockstep (see `../release-checklist.md`).

## Context

The server was hardened over four work items — todo/21 (per-client outbound
worker threads), todo/35 (no blocking send under the client lock), todo/36
(broadcasts and position relay routed onto those workers, bounded drop-oldest
queues) and todo/55 (byte-clone broadcast) — around a single principle:

> a black-holed peer must never stall anything but itself.

`client_ssl::fss_client`, the aircraft side and the library cap-fmu builds on,
had the opposite structure. Every fan-out was a serial loop of blocking calls on
the caller's thread:

- `sendMsgAll()` called `sendMsg()` on each server in turn. A server that
  completes TCP and TLS and then stops reading — closed receive window, frozen
  host — blocks that send until `TCP_USER_TIMEOUT` errors the connection out
  (30 s by default, see decision 26). Every healthy server behind it in the list
  got nothing for that whole window.
- `attemptReconnect()` dialled each pending server in turn: a blocking
  `connect()` plus a TLS handshake (~7 s for a host that drops SYNs, up to 10 s
  for one that accepts TCP and then stalls the handshake), plus a
  `disconnect()` that joins the previous connection's recv thread. A pass cost
  the **sum** of every unreachable entry's timeout.
- `updateServers()` only ever *added*. There was no removal path anywhere in
  `client-ssl.cpp`: entries migrated between the live and pending-reconnect
  lists and never left either. A server deactivated in `config_serverconfig`
  dropped out of the broadcast list, but every client that had ever seen it kept
  it — and kept paying a connect attempt for it every backoff interval, for the
  process lifetime.

The shipped `examples/fake_client.cpp` drives all of it from one thread, and the
README names that example as the starting point for a real client. So the
aircraft's telemetry cadence and its reconnection latency were both set by the
*slowest* server rather than the fastest, and the set of slow servers only ever
grew.

Command *reception* was never affected — commands arrive on each connection's
own recv thread — which is the only reason this was a telemetry-availability
and reconnect-latency defect rather than a command-delivery one.

## Decision

**Give each `client_ssl::fss_server` its own outbound worker**, mirroring the
server-side per-client worker. `sendMsgAll()` and `attemptReconnect()` are now
non-blocking: they schedule, and each server's worker performs its own blocking
I/O. One wedged server stalls only its own thread.

**Telemetry is loss-tolerant, so the queue is bounded and drops the oldest.**
Under sustained backlog a wedged server sheds its stalest report and keeps the
freshest — telemetry only gets less useful with age. The cumulative loss is
available from `getDroppedSends()` and the first drop of each backlog episode
is logged.

**A learned server carries a last-seen time and is dropped after a window.**
Servers broadcast their list every 15 s; four missed rounds (60 s) is the
default before a learned entry is expired, with a WARN naming it. The number
that can be learned is capped, with one WARN when the cap first refuses one.
Config-file servers are exempt from both.

## Why C8 survives the fan-out becoming concurrent

The todo/12 **C8 invariant** — a single `fss_message` instance must never be
sent on two connections at once, because `sendMsg()` stamps the per-connection
sequence id *into the message* — used to hold for free, purely because the loop
was serial. Parallelising it had to re-establish the invariant, not assume it.

It is re-established the way todo/55 already did for server-side broadcasts:
`sendMsgAll()` packs the message **once**, and hands every worker the same
`shared_ptr<const buf_len>`. `fss_connection::sendPacked()` copies those bytes
and stamps only its own copy. No `fss_message` instance is shared, and the
`const` in the type enforces that the shared frame is never mutated. This is
reuse of already-published machinery, not new mechanism.

The consequence worth stating: **`sendMsgAll()` cannot carry a message that
needs the mutating path.** `sendPacked()` refuses `message_type_smm_settings`
outright (it would skip the decision-43 `wipeSecure` scrub), and the client
never sends one. The per-connection sends that *do* mutate — `sendIdentify()`,
`sendVersion()`, the RTT reply — deliberately stay inline on the recv thread,
where a stall can only affect the one connection it belongs to.

## Why a reconnect is harvested by a flag, not by `connected()`

The worker does the dial; the client's next `attemptReconnect()` pass promotes
the server into the live list. Every list mutation stays on the thread that owns
`servers_lock`, so the worker never reaches back into the client.

The worker publishes success only **after `reconnect()` has returned true** —
that is, after the version and identity handshake has been sent. Harvesting on
`connected()` instead would expose the window inside `reconnect()` between
installing the connection and sending that handshake, during which
`sendMsgAll()` could put telemetry ahead of the mandatory version message.
Setting the flag afterwards preserves the previous ordering exactly.

### Early close invalidates the attempt (todo/84)

Clearing a success flag on close was insufficient: the receive thread can
observe close *inside* `reconnect()`, before the worker publishes success.
The worker would then publish a dead connection anyway. A separate gap between
consuming success and promoting the server could strand it in the same way.
With liveness disarmed until the first received message, that dead entry could
remain in the live list indefinitely and never retry.

Close now invalidates both the in-flight attempt and any unconsumed success,
under the server's `outbound_lock`. Only the single outbound worker resets that
invalidation, **after detaching and draining the previous connection's handler**
and before calling the virtual `reconnect()`. Resetting before retirement lets
an in-flight old close invalidate a successful replacement (PR #456). The shared
retirement helper also runs from base `reconnect()` for direct synchronous
callers; that call is a no-op when the worker already retired the connection.
Keeping the worker's reset outside the virtual call preserves reconnect overrides.

The worker publishes success only if `reconnect()` returned true and the attempt
was not invalidated, and clears the busy flag in the same critical section. No
connection generation counter is needed for this publication window: attempts
are serialized and the previous handler has drained before the window opens.

The client refreshes configuration outside its locks, then revalidates retry-list
membership, consumes success, and either promotes or schedules an attempt under
`servers_lock`. The prepared scheduling helper invokes no configuration callbacks.
A callback or overlapping maintenance pass can promote or expire the server while
configuration is read; membership must therefore be checked **after** that read.
A pending-success flag alone is insufficient: another pass can consume it and
promote the entry before a stale pass queues a second dial (PR #456).

`serverRequiresReconnect()` uses the same list lock to invalidate success and move
live entries back to retry. Close therefore either prevents promotion or returns
the promoted entry to retry. The lock order is always `servers_lock` then
`outbound_lock`; the worker holds neither across blocking reconnection or message
callbacks. The low-level public `queueReconnect()` refreshes configuration itself;
its callers manage membership, while client maintenance uses the prepared helper.

Timeout decisions also retain the connection captured with each live server
under `servers_lock` (todo/90). Reading the connection later could capture a
replacement while the worker still exposes the previous connection's liveness.
Before acting, maintenance checks both live membership and connection identity
under that same lock. A live entry has no client-scheduled dial in flight, and
the retained shared pointer prevents address reuse. Retry and expired entries
are ignored, so stale timeouts cannot invalidate a replacement attempt either.
The locked reads explicitly call the base connection accessor: user overrides
must not run under the list lock. Its connection mutex is held only for the
snapshot; callbacks and teardown run after locks are released. Timeout recovery
uses a private validated path rather than the public unconditional
`serverRequiresReconnect()` virtual hook. Both paths still report accepted
status changes through `connectionStatusChange()` outside the list lock.

Final timeout validation also rechecks liveness (PR #458 review). The clock is
sampled outside all locks; then `servers_lock` and the server's `liveness_lock`
serialize validation and retry-list mutation against message timestamp refresh.
A refresh that wins this lock cancels a still-pending timeout. A timeout that
wins commits recovery; later traffic cannot undo that decision. The comparison
rejects receive timestamps equal to or newer than the sampled time, avoiding
unsigned underflow if a receive happens while the clock read is in progress.
Message handling releases `liveness_lock` before admission or other callbacks;
reconnect resets liveness under that lock before installing the handler. The
nested lock order is `servers_lock` -> `liveness_lock` -> `outbound_lock`.

The hook behavior above is an intentional compatibility change, not transparent
preservation of existing overrides. Calling the old unconditional hook after
validation would reopen the lifecycle race; calling arbitrary overrides while
locked could deadlock. Subclasses observing status should migrate to
`connectionStatusChange()`, which remains outside all locks for both paths.
Overrides implementing custom timeout recovery must adapt to internal timeout
scheduling; close/protocol-failure overrides retain their prior behavior. No
new overridable recovery hook is introduced without a connection-bound contract.

`queueReconnect()` also refuses to queue over an unconsumed success. This covers
publication between a maintenance pass's unsuccessful harvest and its subsequent
queue call. Without this guard the worker could retire a healthy connection
before the next pass promoted it.

The handshake-before-telemetry rule is unchanged: publication still follows both
version and identity sends. This fixes queued reconnection lifecycle only; the
admission/status callback ordering identified by todo/86 remains separate work.

`tests/client_fanout_test.cpp` forces close before publication, after publication,
during scheduling of another server (the former harvest/promotion gap), and
after promotion. Each case requires a subsequent dial, admission, and restored
telemetry. Condition-variable gates and queued-send completion fences establish
the ordering without timing sleeps. A separate case pins the unconsumed-success
queue guard. PR #456 adds reentrant maintenance that promotes during another
pass's configuration callback, and a late old close while the worker is acquiring
the previous connection for retirement. Both require service without a second dial.
The retirement test injects the old close at the lifecycle seam; the transport's
in-flight delivery barrier is independently covered by `handler_reentry_test.cpp`.

## Why the worker never touches the `fss_client`

`fss_server` holds a raw back-pointer to its owning `fss_client`, and the
(re)connect path needs three things from it: the requested `TCP_USER_TIMEOUT`,
whether this is a non-aircraft client, and the asset name. Reading them live
from the worker is wrong, and ThreadSanitizer says so — **a data race on the
vptr between `~fss_client()` and the worker**.

The mechanism is worth stating, because it is not obvious and it is not
fixable by ordering. An `fss_client` subclass is destroyed derived-part-first;
by the time the base destructor runs — which is where the workers are joined —
the derived part is already gone and the vptr has been rewritten. A virtual call
arriving from a worker in that window is undefined behaviour whichever vtable it
lands in. There is no join the base class can perform early enough, because the
base class does not get control until the derived destructor has finished.

The window is reachable in an ordinary shutdown, not just in principle: a
subclass that does not call `disconnect()` in its own destructor has its workers
joined only by the base one. Until after 1.4.0 calling it was not enough either:
`fss_client::disconnect()` skipped servers in `reconnect_servers` and
`expired_servers`. A dial in progress then completed during destruction and its
recv thread called handlers on a destroyed cap-fmu object. `disconnect()` now
stops all three lists.

So `fss_server` keeps its own snapshot of those three values, refreshed on the
application's thread — at construction, and at every `queueReconnect()`, which
is what keeps a configuration change picked up per attempt. The worker reads
only its own object. That removes the cross-object access rather than trying to
time it, which is the only version that stays correct for a subclass the library
has never seen. `refreshClientConfig()` reads the client *outside*
`outbound_lock`, because those are virtual calls into consumer code and holding
a lock the worker also takes across arbitrary user code would be its own hazard.

The same shape still exists on the recv thread, which calls
`handleCommandFrom()`/`handlePositionReport()`/`handleSMMSettings()` on the
client — but that predates this work and those calls are the client's own API
surface rather than incidental configuration reads. The library cannot fix that
one: a subclass must call `disconnect()` in its destructor.

## Why expiry is time-based, and driven from `attemptReconnect()`

**Time, not rounds.** The obvious implementation is a per-server counter of
consecutive lists that omitted the entry. It is wrong in a way that matters: the
number of lists a client sees per unit time depends on how many servers it is
connected to, since each broadcasts its own. todo/70 is already a standing
complaint about the one class in the tree that counts ticks instead of reading a
clock; this is new timekeeping and should not repeat it. The clock is injectable
for the same reason every other one in the tree is — so the timing is testable.

**Teardown deferred.** `updateServers()` runs on a recv thread, and the server
being expired can be the very one whose list this is. Disconnecting it there
would have that thread join itself — survivable, because
`fss_connection::disconnect()` detaches in that case rather than deadlocking,
but only by leaking the thread. So `updateServers()` removes the entry from both
lists into a holding list, and `attemptReconnect()` — which already owns
connection lifecycle, on a thread that never holds `servers_lock` across a
blocking call — drains and disconnects it.

**Config-file servers are never expired** and do not count against the cap. They
are the operator's declared intent: a client that lost contact during a server
restart must not prune away the only address it could come back on.
Server-side, a failed read of `config_serverconfig` returns `nullopt` and the
poller keeps its previous cache, so a read outage cannot broadcast an empty list
in the first place (decision 24) — but the client must not depend on that being
true forever, and one empty round expires nothing regardless.

## Alternative deliberately not taken: document the constraint instead

The cheap option was to state in `fss-client-ssl.hpp` and the README that
`sendMsgAll()` and `attemptReconnect()` block for the sum of per-server
timeouts, and leave each integrator to thread it themselves. It is honest, and
it costs no ABI break.

It was rejected for the same reason todo/21 rejected it on the server side: it
pushes an identical hazard onto every consumer and guarantees each solves it
differently — or, more likely, discovers it in flight. cap-fmu is the first
consumer; there will be others.

## Alternative deliberately not taken: just bound the damage

Dropping the client's default `TCP_USER_TIMEOUT` well below 30 s and
round-robining one reconnect per pass would have reduced the worst case in a few
lines with no ABI break. It was rejected because it does not remove the
coupling: a healthy server's telemetry still waits behind an unhealthy one, just
for less long. The tighter timeout remains available per decision 26 and is
complementary.

## Known, bounded cost

A `disconnect()` that lands while a worker is inside a blocking
`connect()`/handshake waits for that attempt to finish. That is bounded by the
connect and handshake timeouts (≈10 s worst case) — the same bound the caller's
thread paid for the same work before this change — but it means shutdown is not
instantaneous when a configured server is unreachable. A subclass that overrides
`reconnect_to()` with something that can block *indefinitely* must make sure
`disconnect()` can release it.

Thread count rises to one worker per server on the aircraft. At the handful of
servers a real deployment configures this is nothing; it is noted here against
decision 23's thread-count concern.

## Where this is pinned

`tests/client_fanout_test.cpp`: a wedged server does not stall telemetry to a
healthy one; a fan-out stamps each connection's own id (the C8 case); a
backlogged queue drops oldest and counts the loss; an unreachable server does
not delay reconnection to a healthy one; repeated `attemptReconnect()` does not
pile up dials. `tests/client_server_list_test.cpp`: expiry after the window,
config servers exempt, a refreshed sighting resets the window, one empty round
expires nothing, expiry disabled by 0, the cap, and the config keys.
`e2e/test_server_list.py` covers the removal direction end to end against a real
server and database — the suite previously only covered learning a server.

The whole unit suite was also run under ThreadSanitizer (`--enable-tsan`), which
is what found the vptr race above; it is clean as shipped. That build is not
part of `make check` by default, so a future change to this machinery should be
re-checked under it deliberately.
