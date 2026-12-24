# Security policy

## Status

FLIPSIDE is pre-release firmware that **has never been flashed to real
hardware**. There are no supported releases yet; `main` is the only
branch that receives fixes. The main safety boundary today is the
flash gate: never write real flash without a verified 1 MiB backup and
a rehearsed recovery path
([`firmware/docs/flash-safety.md`](firmware/docs/flash-safety.md)).

## Reporting a vulnerability

Please report security issues privately through GitHub's private
vulnerability reporting for this repository (Security tab → "Report a
vulnerability") when available. If that is not available, open a GitHub
issue that describes the affected area *without* exploit details, and
the maintainer will follow up privately.

Especially welcome reports:

- Anything that could brick a device or bypass the flash-safety gate.
- Parser bugs reachable from untrusted input: editor protocol frames,
  preset/library/share-bundle files, `.nam` captures, IR uploads,
  backup/restore records, BLE/USB input.
- Credential or key material accidentally committed to the repo.

Please do not test against hardware you do not own, and do not publish
exploit details before a fix is available. There is no bug bounty;
credit in the fix commit is gladly given.
