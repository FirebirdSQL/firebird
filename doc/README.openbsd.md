# OpenBSD build (experimental)

The GNU Make build supports OpenBSD amd64 and i386 with the base-system C++20
compiler. Install GNU Make, CMake, unzip, GNU libtool, Autoconf, Automake, ICU,
libiconv, gettext and gcc-libs before configuring.

From a fresh checkout, run:

```sh
AUTOCONF_VERSION=2.72 AUTOMAKE_VERSION=1.18 JOBS=1 sh builds/posix/check-openbsd.sh
```

Adjust the Autoconf and Automake versions to match the installed packages.
The script builds Firebird, runs the existing common, engine and isql tests,
checks the staged client SDK, and creates and drops a disposable embedded
UTF8 database. Logs and the staged installation are under `.openbsd-check`.
The script requires no running database server.

## Platform notes

- OpenBSD lacks process-shared POSIX mutexes and condition variables. Shared
  mutexes use file locks and shared events use `futex(2)`.
- Build-time ICU headers determine the versioned symbol names. OpenBSD shared
  library ABI versions differ from ICU release versions.
- Direct I/O is unavailable. Requests to disable filesystem caching or use
  direct I/O in gbak and nbackup are rejected.
- An unspecified server bind address uses IPv4 by default. For IPv6, specify
  an IPv6 RemoteBindAddress or set IPv6V6Only for an IPv6 wildcard listener.
- Do not reuse IPC files from unofficial NetBSD-based OpenBSD builds.

See [futex(2)](https://man.openbsd.org/futex.2),
[flock(2)](https://man.openbsd.org/flock.2) and
[pthread_stackseg_np(3)](https://man.openbsd.org/pthread_stackseg_np.3).
