# 93 — Tolerating a lossy link: TCP retries wait at most 1 s

**Decided** 2026-12-23. Shipped in 1.4.0. `tcp_retry_cap_ms` in `src/transport.hpp`, applied to
every client and server connection by `set_tcp_keepalive()`.

## Context

When a packet is lost, TCP waits before sending it again, and doubles the wait
after each failure, up to 120 s by default. Everything sent later is held back
behind the lost packet. On a lossy radio link most of the silence an aircraft
sees is therefore TCP waiting, not the link: packets would get through, but
nothing is being sent.

An aircraft that hears nothing from any server has to return to launch, so
those waits turn a usable link into a failsafe.

The effect was measured in the cap-tests repository with 20 simulated clients
per link and loss applied in both directions (its `todo/37`), using the
equivalent `net.ipv4.tcp_rto_max_ms` sysctl. Two runs, default against a 1 s
cap:

| Link | Connections lost | Median worst silence |
|---|---|---|
| 50% loss | 20 and 24 → 0 and 0 | 47.5 and 29.8 s → 8.5 and 7.7 s |
| 80% loss | 20 and 20 → 4 and 6 | 83.7 and 83.1 s → 17.3 and 18.6 s |

## Decision

Set `TCP_RTO_MAX_MS` to 1000, the lowest value the kernel accepts, on each
connected and accepted socket. Set by the program, not by sysctl, so that it
applies wherever the library is used and to no other traffic on the host.

Each end's cap shortens only its own retries, so both ends need it.

`TCP_USER_TIMEOUT` (`26-client-send-timeout.md`) still decides when a
connection with unacknowledged data is given up: 30 s by default, with or
without the cap. The cap makes TCP give up sooner in two other cases, because
the kernel also limits the number of tries (`net.ipv4.tcp_retries2`, 15 by
default) and they now come 1 s apart. Measured on Linux 7.0:

- **The peer stops reading, and then the link goes silent:** about 15 s instead
  of 30 s. Accepted: FSS messages are small, so a full receive window means the
  peer is already stuck, and any reply from it restarts the count.
- **`tcp_user_timeout_ms` set to 0:** about 15 s instead of about 15 minutes. 0
  is therefore stricter than the default, not more tolerant.

The option needs Linux 6.15. On an older kernel the connection carries on with
the kernel's own backoff and one warning is logged per process.

The cap is applied once connected. The client's handshake keeps the default
backoff, which `TCP_SYNCNT` already limits to two retries. (The sysctl used for
the measurements covers the handshake too.)

A link whose round trip is longer than 1 s would have data sent again that was
not lost. The measurements used round trips well below that; if such a link is
ever used, raise the cap.

## The server's heartbeat does not wait for replies

The server sends each client an RTT request every second, and an aircraft with
nothing else to listen to relies on them to know the server is there. The server
used to hold back the next request for up to 10 s while one was unanswered, so
one slow reply silenced it. It now sends every second regardless.

The server used to disconnect a client once any single request had gone
unanswered for `client_timeout` (30 s by default). With a request every second
that would punish a slow client: if a reply came 20 s late, the next request
would already be 19 s old, and 11 s of silence would end the connection. That
check is gone. The server disconnects a client after `client_timeout` without
any response, which it already checked separately.

Some requests are never answered. After a gap they can arrive together, more
than the client's outbound queue holds, and it drops the oldest replies. A
response therefore also clears every earlier request.

## Comms loss is reported before the connection is given up

An aircraft has to be returning to launch within 30 s of the last message it
received from any server. The client used to notice silence only at its 30 s
server timeout, which left no time to act, and noticing it closed the
connection.

The two are now separate. After 25 s of silence (`silence_limit_ms`) a server
stops counting towards the reported connection status, and
`connectionStatusChange()` says so. The connection stays open, telemetry is still
sent on it, and the next message makes the server count again. At 30 s the
connection is closed and redialled, as before.

25 s leaves 5 s for the check interval and the aircraft's own response. The check
runs in `attemptReconnect()`, so an application that calls it less often than
every few seconds uses up that margin. It does not have a thread of its own
because a status callback from a library thread would race with the destruction
of the application's `fss_client` subclass.

A server that has not admitted the client was never counted, so silence does not
change its status.

## Redials back off until the server admits the client

The check above wants `attemptReconnect()` called every second, so that call can
no longer be what limits how often a server is dialled. The library's backoff
used to be reset as soon as a connection was made. A server that accepts the
connection and then drops it, because its database fail-safe is active or it
still holds the aircraft's previous session, would have been dialled every
second, each time with a full TLS handshake over the radio link.

The backoff is now reset when the server admits the client. After losing a
server that had admitted it, the client still redials at once. After a dial that
connects without being admitted, it waits about 2, 4, 8 and then 10 s (each
+/-25%). 10 s rather than the 30 s used for a server that cannot be reached,
because this one is reachable and may admit the aircraft at any moment.

Dials that fail to connect keep their own delay, and connecting resets it. With
one shared delay, a lossy link where some dials connect and some fail would push
the wait towards 30 s, and an aircraft in a comms-loss RTL could take longer to
get back in touch than before.

A server that admits the client and then drops it is still redialled at once each
time. One way this can repeat is two clients holding one identity with
`duplicate_identity_policy` set to `evict_oldest`, which is not the default.

## Alternatives not taken

- **`TCP_THIN_LINEAR_TIMEOUTS`**, which older kernels have. In the same
  measurements it lost 4 and 9 connections at 50% loss and 20 and 22 at 80%,
  and did not speed up recovery from a 20 s blackout.
- **UDP heartbeats.** These would avoid TCP's ordering altogether, but need a
  second authenticated channel. Worth revisiting if 80% loss has to be
  tolerated: the cap alone still leaves some silences over 25 s there.
