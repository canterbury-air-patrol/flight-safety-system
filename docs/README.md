# Design record

This directory is the project's tracked design record. It holds the things a
future maintainer cannot recover from the code or from `git log`:

- **`decisions/`** — one file per settled design decision, including the
  alternatives that were considered and *rejected*, and the evidence behind the
  rejection. These are written to be read years later, by someone who has only
  the repository.
- **`release-checklist.md`** — the steps that must be performed when cutting a
  release, including the ABI check that a soname bump depends on.

## What does *not* live here

Open work items, scratch plans and in-progress investigation notes live in the
gitignored `todo/` directory (see `.gitignore`, "Local working notes"). Those
are transient by nature. When a `todo/` item ships and leaves behind a decision
worth keeping, the decision is promoted into `decisions/` and the plan file is
deleted.

## Numbering

Decision files are named `NN-slug.md`, where `NN` is the number of the `todo/`
item the decision came from. The numbering is deliberately preserved so that
existing citations stay resolvable: a commit message reading
`feat(server): todo/49 …`, or a code comment reading "see todo/49", refers to
the same decision now recorded in `decisions/49-server-command-id-semantics.md`.

Numbers are historical identifiers, not an ordering. A decision that spans
several `todo/` items is filed under all of them (`34-45-47-…`).

## The record

| Decision | Subject |
|---|---|
| [16 — `-fanalyzer` evaluated and not adopted](decisions/16-gcc-fanalyzer-not-adopted.md) | Static-analysis tooling |
| [23 — supported scale: tens of aircraft](decisions/23-supported-scale-assumption.md) | Standing assumption |
| [24 — database reads report failure by status, never throw](decisions/24-database-read-error-control-flow.md) | Database seam |
| [25 — transport callbacks run without the connection's lock](decisions/25-transport-callback-reentrancy.md) | Standing assumption |
| [26 — client send timeouts use `TCP_USER_TIMEOUT`, not `SO_SNDTIMEO`](decisions/26-client-send-timeout.md) | Transport |
| [31 — duplicate asset identity rejects the newcomer](decisions/31-duplicate-identity-policy.md) | Server policy |
| [34/45/47 — the database fail-safe is one latched degraded state](decisions/34-45-47-db-failsafe-latch.md) | Safety behaviour |
| [43 — `secure_string` scope](decisions/43-secure-string-scope.md) | Security boundary |
| [46 — no `statement_timeout`; DB stalls are bounded at the socket](decisions/46-no-statement-timeout.md) | Database seam |
| [48 — a terminal command ack is final for its dispatch](decisions/48-command-ack-terminal-finality.md) | Protocol / audit |
| [49 — the FMU command identifier is per-server](decisions/49-server-command-id-semantics.md) | Protocol |
| [51 — optional trailing wire fields are prefix-closed](decisions/51-optional-trailing-field-rule.md) | Protocol |
| [66/67 — the client fans out through per-server workers, and prunes what it learns](decisions/66-67-client-outbound-fanout.md) | Client library |
| [68 — command acks name the row; redelivery ends at a terminal ack](decisions/68-command-redelivery-and-ack-keying.md) | Protocol / audit |
| [71 — the v2 sequence check is server-side only](decisions/71-client-sequence-not-enforced.md) | Protocol |
| [73 — the server verifies the database schema at startup](decisions/73-startup-schema-verification.md) | Database seam |
| [76 — a position report records whether it is GPS-backed](decisions/76-gps-fix-recording.md) | Safety visibility |
| [77 — duplicate-identity events are recorded for operators](decisions/77-duplicate-identity-events.md) | Safety visibility |
| [80 — a retired asset cannot fly](decisions/80-retired-asset-enforcement.md) | Server policy |
| [87 — an explicit admission signal for non-aircraft sessions](decisions/87-feeder-admission-signal.md) | Protocol |
| [93 — tolerating a lossy link: TCP retries wait at most 1 s](decisions/93-lossy-link-tolerance.md) | Transport |
| [97 — a separate rate limit for non-aircraft clients](decisions/97-feeder-rate-limit.md) | Server policy |
| [102 — a pending command has no age limit](decisions/102-pending-command-has-no-age-limit.md) | Known limitation |

## Comments and decisions: which carries what

Both are load-bearing and neither replaces the other, but they answer different
questions and should stop holding two copies of the same argument (todo/75).

- **A code comment** is read by someone holding the function signature, usually
  mid-edit. It carries the **invariant or constraint they could get wrong**:
  lock ordering, lifetime proofs, "this must not be called with X held", the
  claim plus a citation. The test for keeping text inline is *would someone
  editing this line get it wrong without it?*
- **A decision file** is read by someone asking why the code is shaped this way,
  possibly years later, holding only the repository. It carries the
  **argument**: the context, the alternatives, the evidence behind each
  rejection, and what would justify revisiting.

Two consequences, both applied **opportunistically** — whenever a file is
touched for other reasons, never as a sweep or a dedicated churn commit:

1. Where a decision file exists, a header comment that restates its argument
   shrinks to the invariant plus `see docs/decisions/NN-…`. Motivation,
   alternatives and history go; invariants and proofs stay.
2. Rationale found existing **only** as a comment gets promoted to a decision
   file. This is the direction with independent value: an argument that lives in
   one comment is one refactor away from being lost, and unlike a duplicate it
   cannot be recovered from anywhere else.
   [12 (C7)](decisions/12-listen-socket-is-a-connection.md) was promoted exactly
   this way.

## Citing a decision

New code comments, `CHANGELOG.md` entries and commit messages should cite the
tracked path (`docs/decisions/49-…`) rather than the bare `todo/49`, so the
reference resolves in any clone. Existing `todo/NN` citations in the tree are
retargeted opportunistically, whenever a file is touched for other reasons —
the table above is the map in the meantime.

Citations to *other repositories'* todo items (cap-fmu, `CAP/test-plan`) can
never resolve locally, so they always carry a one-line gloss of what the
referenced item is about.
