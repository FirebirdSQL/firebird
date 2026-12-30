# OpenBSD build (experimental)

The GNU Make build supports OpenBSD amd64 and i386 with the base-system C++17
compiler. Install GNU Make, CMake, unzip, GNU libtool, Autoconf, Automake, ICU,
libiconv, gettext and gcc-libs before configuring.

From a fresh checkout, run:

```sh
AUTOCONF_VERSION=2.72 AUTOMAKE_VERSION=1.18 JOBS=1 sh builds/posix/check-openbsd.sh
```

Adjust the Autoconf and Automake versions to match the installed packages.
The script builds Firebird, runs the existing common and engine tests, checks
the staged client SDK, and creates and drops a disposable embedded UTF8 database.
Logs and the staged installation are under `.openbsd-check`.

## Platform notes

- OpenBSD lacks process-shared POSIX mutexes and condition variables. Shared
  mutexes use file locks and shared events use `futex(2)`.
- The loaded ICU module determines versioned symbol names. OpenBSD shared
  library ABI versions differ from ICU release versions.
- Direct I/O is unavailable. Requests to disable filesystem caching or use
  direct I/O in gbak and nbackup are rejected.
- A default wildcard listener serves IPv4 and IPv6 on separate sockets.
  Set IPv6V6Only for an IPv6-only wildcard listener.
- Do not reuse IPC files from earlier experimental or NetBSD-based OpenBSD builds.

See [futex(2)](https://man.openbsd.org/futex.2) and
[flock(2)](https://man.openbsd.org/flock.2).
