# Sample logger plugin: fbSampleLogger

It prints every log message with its key/value pairs to stdout.
Do not use it in production - it is only a starting point for your own plugin!

## Files in this directory

- `StdoutLogger.cpp` - the plugin, implements `Firebird::ILoggerPlugin`.
- `Makefile` - standalone build, only needs the public headers in
  `$(ROOT)/include`; the plugin is not linked with fbclient.
- `README.md` - this file.

## Build (from this directory)

```sh
make [ROOT=/path/to/firebird]
```

`ROOT` defaults to `../..`, i.e. the source tree layout used by the other examples.
To build against an installed server, pass its root explicitly:

```sh
make ROOT=/opt/firebird
```

This produces `libfbSampleLogger.so` in the current directory (or in `$OUT/plugins`
when `OUT` is given).

## Install

```sh
make install [ROOT=/path/to/firebird]
```

This copies the plugin library into `$(ROOT)/plugins`. No plugin
configuration file is needed - the sample ignores its `IPluginConfig`.

## Enable the plugin in firebird.conf

```ini
LoggerPlugin = fbSampleLogger
```

More than one logger plugin may be configured; every log message is sent to all
of them. Each message arrives as key/value pairs plus the text. Messages logged
in the context of a database carry the key `database` (its alias or file name) and,
when available, `attachment_id`, `transaction_id`, `user` and `remote_address`.

Output format (one line per message, flushed immediately):

```text
fbSampleLogger [YYYY-MM-DD HH:MM:SS] <LEVEL> <key>=<value> ...: <text>
```

`<LEVEL>` is `DEBUG`, `INFO`, `WARNING`, `ERROR` or `FATAL`.

## Notes

- The server calls `log()` from multiple threads; output is serialized with a
  mutex inside the plugin.
- Where the text goes depends on the process: for an embedded application it
  is the application's stdout, for the guardian/server it is the server's
  stdout (often redirected to a log by the service manager).
- Returning from `log()` with a clean status means "message handled".
