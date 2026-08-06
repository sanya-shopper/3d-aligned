# Project Notes — `aligned`

Running log of context from working sessions. Newest session at the bottom.
Each entry records: what was asked, what was decided, what was done, and any
open questions. The goal is that a future session (human or agent) can pick up
from this file alone.

## Conventions

- **Dates are absolute** (YYYY-MM-DD), never "yesterday" / "last week".
- **Decisions** get their own bullet and say *why*, not just *what*.
- **Open questions** stay listed until answered, then move to Decisions.
- This file is source, not output: it is committed and kept current as we go.

## Project summary

*(To be filled in once the project's purpose is established.)*

The repository was created empty on 2026-08-06 under
`/Users/thv/Claude/Projects/aligned`. No code, language, or toolchain chosen yet.

## Decisions

| Date | Decision | Rationale |
|------|----------|-----------|
| 2026-08-06 | Fresh git repo initialized in `/Users/thv/Claude/Projects/aligned` | Requested at session start; work should be versioned from the first commit. |
| 2026-08-06 | Chat context tracked in `NOTES.md` at repo root | Keeps session context durable and reviewable in git history rather than living only in a conversation. |

## Open questions

- What is `aligned` meant to be? (Name suggests AI-alignment-related work, but
  that is an inference, not a stated goal.)
- Is a learning document (`.tex` → `aligned.pdf`) in scope, per the standing
  project protocol in `Projects/CLAUDE.md`?
- Language / toolchain, and therefore what the test setup should be.

## Session log

### 2026-08-06 — Session 1: repo bring-up

**Asked:** Start a fresh git repo and take notes on the chat in a repo file to
keep track of context.

**Done:**
- `git init` in `/Users/thv/Claude/Projects/aligned` (was an empty directory).
- Created this `NOTES.md` with conventions, decisions, open questions, and a
  session log.
- Added a `.gitignore` covering common macOS / editor / build cruft.

**Notes:**
- No tests exist yet, so the "check for green before commit" rule is not yet
  applicable; it should be honored as soon as there is anything to test.
- No git remote configured, so nothing is pushed. Add one when there is a
  destination.
