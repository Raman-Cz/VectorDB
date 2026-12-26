# Security

vecwell 0.1 is alpha software, and no outside person has reviewed its security. Use it for data that you can lose and that others may see.
The exact rules are in [docs/API.md](docs/API.md) section 9 and [docs/DESIGN.md](docs/DESIGN.md) section 15.

**Report a problem:** open an issue at https://github.com/Raman-Cz/VectorDB/issues. Issues are public, so do not put private data in one.

## What the server protects against

The main danger for a local server is the browser. A web page that you visit can send requests to programs on your own machine.

| Attack | Protection |
|---|---|
| Another machine connects | The server listens on `127.0.0.1` and `[::1]` only, the two addresses of the own machine. No option changes this |
| Another program takes the port on one of the two addresses, to get your requests and your key | The server does not start |
| A web page sends a request | The browser names the page in the headers `Origin` or `Sec-Fetch-Site`, and the server refuses such requests. With `--dashboard`, only the server's own page may ask. The server never sends a CORS header, so no other page can read an answer |
| A web page uses a plain form | A `POST` must have the content type `application/json`. A form cannot send that |
| A web page points its own name to `127.0.0.1` ("DNS rebinding") | The `Host` header must be `127.0.0.1`, `localhost` or `[::1]`, with our port |
| Another program on the machine calls the server | Only if you set a key: `VECWELL_API_KEY=... vecwell serve <folder>`. The key has 16 to 4,096 printable ASCII letters and no space. Every request except `health` then needs `Authorization: Bearer <key>` |
| A client sends or asks too much | Limits for one body (64 MiB), all bodies together (256 MiB), all answers together (512 MiB), requests at once (128) and time (30 s) |
| A request asks for a backup into any folder | Backups need `--backup-dir`, and go only below this folder |

## What the server does not protect against

- **Without a key, every program and every account on this machine can read, change and delete everything.**
- With a key, the traffic is still plain HTTP. Never put the server behind a tunnel or a proxy that others can reach.
- There is one key, and it opens everything. There are no accounts and no read-only access.
- **A filter is not access control.** For customers who must not see each other's rows, use one folder for each.
- 200 clients that send requests slowly can delay everybody for up to 5 s, also `health`.

## The files

- **Nothing is encrypted.** Whoever can read the folder can read all rows. Turn on the encryption of your disk (FileVault on a Mac).
- vecwell creates the folder for your account only (mode 0700), and its files too (0600). It refuses a folder that belongs to another user or that other users can change.
- The checksums are for accidents, not for attackers. Somebody who can write to the folder can change rows and repair the checksums, and nobody notices.
- **A database from a stranger** can hold wrong rows or a wrong index, and then the answers are wrong. The code that reads files checks each position and length before it uses them. The aim is that no file can reach memory outside of its own data. Tests with changed files look for mistakes in this, and they can miss one.
- `MANIFEST` and each log hold the same random secret. It lets the program tell its own log from bytes that a client stored. It protects no row. Do not publish a database folder that you still use.

## What "deleted" covers

A purge removes the bytes of deleted rows from the files in the database folder. It cannot reach:

- backups and exports, also those that vecwell made;
- snapshots of the operating system, such as Time Machine;
- the swap file, and old blocks inside an SSD, which the drive erases later.

A deleted row leaves every answer at once. Its bytes leave the files when a purge finishes: on request, or by itself when the delete is 7 days old and the database is open.
