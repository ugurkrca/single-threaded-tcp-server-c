# Single-Threaded TCP Multiplexing Server in C

A POSIX C client-server project that implements a single-threaded TCP server using `select()` for I/O multiplexing. The server manages multiple wizard and professor clients, tracks per-client state, processes line-based TCP commands, enforces idle timeouts, and performs graceful shutdown on `SIGINT`.

## Features

- TCP server implemented in C
- Single-threaded I/O multiplexing with `select()`
- No thread-per-client model
- Wizard and professor client programs
- Per-client state management
- Line-based protocol
- Partial read handling with per-client line buffers
- Server-side output buffering for partial writes
- Maximum client capacity enforcement
- Idle client timeout
- Graceful shutdown on `SIGINT`
- Per-wizard spellbook state
- Dynamic ingredient updates through commands

## Programs

| Program | Role |
|---|---|
| `hogwarts` | TCP server |
| `wizard` | Wizard client |
| `professor` | Professor client |

## Build

```bash
make
