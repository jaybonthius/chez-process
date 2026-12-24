# chez-process

Processes and pseudo-terminals for threaded Chez Scheme 10.4.1: spawn programs with argument vectors, an environment, a directory, pipes or a pty, then signal them and wait for their exit status, without blocking the collector.

```sh
make SCHEME=/path/to/chez-10.4.1/scheme build
make SCHEME=/path/to/chez-10.4.1/scheme test
make SCHEME=/path/to/chez-10.4.1/scheme sanitize
make SCHEME=/path/to/chez-10.4.1/scheme bench
```

Requires Linux 5.4 or later with glibc 2.34 or later or musl, or macOS 11 or later on Apple silicon or Intel; building needs a C compiler as `cc` and, on Linux, the headers of Linux 5.4 or later. The tests pass on glibc 2.34, 2.35 and 2.39, on musl 1.2.6 (`make test-alpine`, which needs podman), and on macOS 26.

iOS lets a program start no other. The library loads there, and `spawn-process` and `run-process` raise `&spawn-unsupported-error`, a kind of `&spawn-error`, which `spawn-unsupported-error?` tells from a missing program:

```scheme
(guard (c [(spawn-unsupported-error? c) 'nothing-starts-here]
          [(spawn-error? c) (system-error-errno c)])
  (spawn-process "git" '("status")))
```

`make static` builds `build/static/SYSTEM/libchez-process.a`, for a program that links this library's C; `CC`, `AR` and `CFLAGS` choose the compiler, and `SYSTEM=ios` builds it for iOS. The program must keep its names where `dlsym` finds them: `-rdynamic` and `--whole-archive` on Linux, `-force_load` on macOS, and no `strip` that removes them. `make test-static` links such a Chez and runs the tests on it, and `make test-ios` tests iOS's refusal on a Mac.

Signal numbers are the system's own: a number above 31 is refused on macOS. On Linux a process is followed through a pidfd; on macOS through a kqueue, and a child given a pty starts by `fork`, since `posix_spawn` there opens the pty before the new session exists and so never makes it the child's terminal.

A group whose members have all ended but are not yet reaped takes a signal, to no effect, on macOS as on Linux, though macOS's own call refuses it.

`(pid-alive? pid)` tells whether a process this library may not have started still exists: true for a zombie, and for another user's process, which cannot be signalled.
