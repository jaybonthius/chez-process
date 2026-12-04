#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include "system.h"

#define NEGATED(e) (-(int64_t)(e))

/* A stream is one end of a pipe or a pty master. A call in flight keeps the
   descriptor open: closing from another thread wakes the call through the
   eventfd, and the last one out closes the descriptor, so a blocked call
   never reads a number the kernel has given to another file. */
typedef struct {
  pthread_mutex_t mutex;
  int fd;
  wake wake;
  int pty;
  int users;
  atomic_int closing;
} stream;

static int close_fd(int fd) {
  return fd >= 0 ? close(fd) : 0;
}

EXPORT stream *chez_process_stream_new(int fd, int pty) {
  stream *s = malloc(sizeof *s);
  if (!s) return NULL;
  int error = sys_wake_open(&s->wake);
  if (error) {
    free(s);
    errno = error;
    return NULL;
  }
  pthread_mutex_init(&s->mutex, NULL);
  s->fd = fd;
  s->pty = pty;
  s->users = 0;
  atomic_init(&s->closing, 0);
  return s;
}

static int enter(stream *s) {
  pthread_mutex_lock(&s->mutex);
  int ok = !atomic_load(&s->closing);
  if (ok) s->users++;
  pthread_mutex_unlock(&s->mutex);
  return ok;
}

static void leave(stream *s) {
  pthread_mutex_lock(&s->mutex);
  if (--s->users == 0 && atomic_load(&s->closing)) {
    close_fd(s->fd);
    s->fd = -1;
  }
  pthread_mutex_unlock(&s->mutex);
}

EXPORT void chez_process_stream_close(stream *s) {
  pthread_mutex_lock(&s->mutex);
  if (!atomic_load(&s->closing)) {
    atomic_store(&s->closing, 1);
    sys_wake_signal(&s->wake);
    if (s->users == 0) {
      close_fd(s->fd);
      s->fd = -1;
    }
  }
  pthread_mutex_unlock(&s->mutex);
}

/* Gives the descriptor to the caller and leaves the stream closed. */
EXPORT int chez_process_stream_take(stream *s) {
  pthread_mutex_lock(&s->mutex);
  int fd = -1;
  if (!atomic_load(&s->closing) && s->users == 0) {
    atomic_store(&s->closing, 1);
    fd = s->fd;
    s->fd = -1;
  }
  pthread_mutex_unlock(&s->mutex);
  return fd;
}

EXPORT void chez_process_stream_free(stream *s) {
  chez_process_stream_close(s);
  sys_wake_close(&s->wake);
  pthread_mutex_destroy(&s->mutex);
  free(s);
}

static int await(stream *s, short events) {
  struct pollfd fds[2] = {{s->fd, events, 0}, {s->wake.watch, POLLIN, 0}};
  for (;;) {
    if (atomic_load(&s->closing)) return 0;
    int n = poll(fds, 2, -1);
    if (n < 0) {
      if (errno == EINTR) continue;
      return -errno;
    }
    if (fds[1].revents) return 0;
    if (fds[0].revents) return 1;
  }
}

#define CLOSED INT64_MIN

/* A pty master reports the end of its session as EIO, which is its end of
   file. */
EXPORT int64_t chez_process_stream_read(stream *s, void *buffer, size_t count) {
  if (!enter(s)) return CLOSED;
  int64_t result;
  for (;;) {
    if (atomic_load(&s->closing)) {
      result = CLOSED;
      break;
    }
    ssize_t n = read(s->fd, buffer, count);
    if (n >= 0) {
      result = n;
      break;
    }
    if (errno == EINTR) continue;
    if (errno == EIO && s->pty) {
      result = 0;
      break;
    }
    if (errno != EAGAIN) {
      result = NEGATED(errno);
      break;
    }
    int ready = await(s, POLLIN);
    if (ready <= 0) {
      result = ready == 0 ? CLOSED : ready;
      break;
    }
  }
  leave(s);
  return result;
}

EXPORT int64_t chez_process_stream_write(stream *s, const void *buffer, size_t count) {
  if (!enter(s)) return CLOSED;
  int64_t result;
  for (;;) {
    if (atomic_load(&s->closing)) {
      result = CLOSED;
      break;
    }
    ssize_t n = write(s->fd, buffer, count);
    if (n >= 0) {
      result = n;
      break;
    }
    if (errno == EINTR) continue;
    if (errno != EAGAIN) {
      result = NEGATED(errno);
      break;
    }
    int ready = await(s, POLLOUT);
    if (ready <= 0) {
      result = ready == 0 ? CLOSED : ready;
      break;
    }
  }
  leave(s);
  return result;
}

static int set_nonblocking(int fd) {
  int flags = fcntl(fd, F_GETFL);
  return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

EXPORT spec *chez_process_spec_new(void) {
  spec *s = calloc(1, sizeof *s);
  if (!s) return NULL;
  s->inherit_environment = 1;
  s->group = -1;
  s->pty_slave = -1;
  for (int i = 0; i < 3; i++) s->fd[i] = -1;
  return s;
}

static void free_strings(char **v, size_t n) {
  for (size_t i = 0; i < n; i++) free(v[i]);
  free(v);
}

EXPORT void chez_process_spec_free(spec *s) {
  free_strings(s->argv, s->argc);
  free_strings(s->envp, s->envc);
  free(s->directory);
  free(s->program);
  free(s->pty);
  close_fd(s->pty_slave);
  free(s);
}

static int push(char ***v, size_t *n, size_t *capacity, const char *string) {
  if (*n + 2 > *capacity) {
    size_t c = *capacity ? *capacity * 2 : 8;
    char **grown = realloc(*v, c * sizeof **v);
    if (!grown) return -1;
    *v = grown;
    *capacity = c;
  }
  char *copy = strdup(string);
  if (!copy) return -1;
  (*v)[(*n)++] = copy;
  (*v)[*n] = NULL;
  return 0;
}

static int replace(char **field, const char *string) {
  char *copy = strdup(string);
  if (!copy) return -1;
  free(*field);
  *field = copy;
  return 0;
}

EXPORT int chez_process_spec_argument(spec *s, const char *a) {
  return push(&s->argv, &s->argc, &s->arg_capacity, a);
}

EXPORT int chez_process_spec_environment(spec *s, const char *binding) {
  s->inherit_environment = 0;
  return push(&s->envp, &s->envc, &s->env_capacity, binding);
}

EXPORT void chez_process_spec_empty_environment(spec *s) {
  s->inherit_environment = 0;
}

EXPORT int chez_process_spec_program(spec *s, const char *p) {
  return replace(&s->program, p);
}

EXPORT int chez_process_spec_directory(spec *s, const char *d) {
  return replace(&s->directory, d);
}

EXPORT int chez_process_spec_pty(spec *s, const char *path) {
  return replace(&s->pty, path);
}

/* The spec owns the descriptor from here on. */
EXPORT void chez_process_spec_pty_slave(spec *s, int fd) {
  s->pty_slave = fd;
}

EXPORT void chez_process_spec_stdio(spec *s, int which, int kind, int fd) {
  s->kind[which] = kind;
  s->fd[which] = fd;
}

EXPORT void chez_process_spec_session(spec *s, int session, int group) {
  s->session = session;
  s->group = group;
}

static const char *lookup(char **envp, const char *name) {
  size_t n = strlen(name);
  for (char **e = envp; e && *e; e++) {
    if (strncmp(*e, name, n) == 0 && (*e)[n] == '=') return *e + n + 1;
  }
  return NULL;
}

/* PATH is searched in the child's environment, as execvp would search it in
   the child. A file found but not executable is remembered, as execvp
   reports EACCES rather than ENOENT then. */
static int resolve(const spec *s, char **out) {
  if (strchr(s->program, '/')) return (*out = strdup(s->program)) ? 0 : ENOMEM;
  if (!*s->program) return ENOENT;
  const char *path = lookup(s->inherit_environment ? sys_environ() : s->envp, "PATH");
  if (!path) path = "/bin:/usr/bin";
  int denied = 0;
  size_t length = strlen(s->program);
  for (const char *p = path;; p++) {
    const char *end = p;
    while (*end && *end != ':') end++;
    size_t dir = end - p;
    char *candidate = malloc(dir + length + 3);
    if (!candidate) return ENOMEM;
    if (dir == 0) {
      memcpy(candidate, "./", 2);
      dir = 2;
    } else {
      memcpy(candidate, p, dir);
      candidate[dir++] = '/';
    }
    memcpy(candidate + dir, s->program, length + 1);
    struct stat st;
    if (stat(candidate, &st) == 0 && S_ISREG(st.st_mode)) {
      if (access(candidate, X_OK) == 0) {
        *out = candidate;
        return 0;
      }
      denied = 1;
    }
    free(candidate);
    if (!*end) break;
    p = end;
  }
  return denied ? EACCES : ENOENT;
}

EXPORT int chez_process_spec_result(spec *s, int i) {
  return s->result[i];
}

/* Opening the slave as a session leader with no controlling terminal
   makes it the controlling terminal. Standard input is wired last, so that
   the slave is on 0 while standard output and error are taken from it. */
int spawn_stdio_actions(const spec *s, int pipes[3][2], posix_spawn_file_actions_t *actions) {
  int error = 0;
  if (s->pty) error = posix_spawn_file_actions_addopen(actions, 0, s->pty, O_RDWR, 0);
  static const int order[3] = {1, 2, 0};
  for (int k = 0; k < 3 && !error; k++) {
    int i = order[k];
    switch (s->kind[i]) {
      case STDIO_INHERIT:
        break;
      case STDIO_NULL:
        error = posix_spawn_file_actions_addopen(actions, i, "/dev/null",
                                                 i == 0 ? O_RDONLY : O_WRONLY, 0);
        break;
      case STDIO_PIPE:
        error = posix_spawn_file_actions_adddup2(actions, pipes[i][i == 0 ? 0 : 1], i);
        break;
      case STDIO_FD:
        error = posix_spawn_file_actions_adddup2(actions, s->fd[i], i);
        break;
      case STDIO_STDOUT:
        error = posix_spawn_file_actions_adddup2(actions, 1, 2);
        break;
      case STDIO_PTY:
        if (i != 0) error = posix_spawn_file_actions_adddup2(actions, 0, i);
        break;
    }
  }
  return error;
}

/* Chez ignores SIGPIPE, and an ignored signal stays ignored across exec;
   a mask blocked for signalfd would be inherited too. */
int spawn_attributes(const spec *s, posix_spawnattr_t *attributes, short flags) {
  sigset_t all, none;
  /* Not sigfillset, which leaves out glibc's internal signals: glibc 2.34 to
     2.37's posix_spawn ignores those in the child unless they are named. */
  memset(&all, 0xff, sizeof all);
  sigemptyset(&none);
  flags |= POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK;
  int error = posix_spawnattr_setsigdefault(attributes, &all);
  if (!error) error = posix_spawnattr_setsigmask(attributes, &none);
  if (s->session) {
    flags |= POSIX_SPAWN_SETSID;
  } else if (s->group >= 0) {
    flags |= POSIX_SPAWN_SETPGROUP;
    if (!error) error = posix_spawnattr_setpgroup(attributes, s->group);
  }
  if (!error) error = posix_spawnattr_setflags(attributes, flags);
  return error;
}

/* The result lands in the spec, which is C memory, so that this call can
   let collections run while it searches PATH and waits for the exec. */
EXPORT int chez_process_spec_spawn(spec *s) {
  int *out = s->result;
  int pipes[3][2] = {{-1, -1}, {-1, -1}, {-1, -1}};
  char *path = NULL;
  int error = resolve(s, &path);
  if (error) return error;
  for (int i = 0; i < 3 && !error; i++) {
    if (s->kind[i] == STDIO_PIPE) error = sys_pipe(pipes[i]);
  }
  char **envp = s->inherit_environment ? sys_environ() : (s->envp ? s->envp : (char *[]){NULL});
  pid_t pid = -1;
  int handle = -1;
  if (!error) error = sys_launch(s, path, envp, pipes, &pid, &handle);
  free(path);

  for (int i = 0; i < 3; i++) {
    int child_end = i == 0 ? 0 : 1;
    close_fd(pipes[i][child_end]);
    int parent_end = pipes[i][1 - child_end];
    if (error) {
      close_fd(parent_end);
      parent_end = -1;
    } else if (parent_end >= 0) {
      set_nonblocking(parent_end);
    }
    out[2 + i] = parent_end;
  }
  out[0] = pid;
  out[1] = handle;
  return error;
}

EXPORT int chez_process_await(int handle, int timeout) {
  struct pollfd fd = {handle, POLLIN, 0};
  for (;;) {
    int n = poll(&fd, 1, timeout);
    if (n >= 0) return n;
    if (errno != EINTR) return -errno;
  }
}

EXPORT int chez_process_signal_group(int group, int signal) {
  return kill(-group, signal) < 0 ? errno : 0;
}

EXPORT int chez_process_kill(int pid, int signal) {
  return kill(pid, signal) < 0 ? errno : 0;
}

/* getpriority returns -1 for a nice value of -1 as well as for a failure,
   so errno is cleared before the call and read after it, with nothing
   between that could set it. */
EXPORT int chez_process_priority(int pid, int *nice) {
  errno = 0;
  int value = getpriority(PRIO_PROCESS, pid);
  if (value == -1 && errno != 0) return errno;
  *nice = value;
  return 0;
}

EXPORT int chez_process_set_priority(int pid, int nice) {
  return setpriority(PRIO_PROCESS, pid, nice) < 0 ? errno : 0;
}

EXPORT int chez_process_own_group(void) {
  return getpgrp();
}

static const int signal_numbers[] = {SIGHUP,  SIGINT,  SIGQUIT, SIGKILL, SIGUSR1, SIGUSR2,
                                     SIGTERM, SIGCONT, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU,
                                     SIGWINCH, SIGALRM, SIGPIPE, SIGCHLD, SIGABRT, SIGSEGV};

EXPORT int chez_process_signal_number(int index) {
  return index >= 0 && index < (int)(sizeof signal_numbers / sizeof *signal_numbers)
             ? signal_numbers[index]
             : -1;
}

EXPORT int chez_process_signal_count(void) {
  return NSIG - 1;
}

/* Input is written while both outputs are read, so that neither side waits
   on a full pipe. */

typedef struct {
  char *data;
  size_t size, capacity;
} buffer;

static int grow(buffer *b, size_t need) {
  if (b->size + need <= b->capacity) return 0;
  size_t c = b->capacity ? b->capacity : 65536;
  while (c < b->size + need) c *= 2;
  char *data = realloc(b->data, c);
  if (!data) return ENOMEM;
  b->data = data;
  b->capacity = c;
  return 0;
}

typedef struct {
  buffer out, err;
} exchange;

EXPORT int chez_process_exchange(stream *in, const char *input, size_t input_size, stream *out,
                                 stream *err, exchange **result) {
  exchange *x = calloc(1, sizeof *x);
  if (!x) return ENOMEM;
  *result = x;
  stream *streams[3] = {in, out, err};
  int entered[3] = {0, 0, 0};
  int open[3];
  int error = 0;
  for (int i = 0; i < 3; i++) {
    entered[i] = streams[i] && enter(streams[i]);
    open[i] = entered[i];
  }
  size_t written = 0;
  for (;;) {
    /* The child sees end of file only once its input is closed. */
    if (open[0] && written == input_size) open[0] = 0;
    if (entered[0] && !open[0]) {
      leave(streams[0]);
      entered[0] = 0;
      chez_process_stream_close(streams[0]);
    }
    if (error || !(open[0] || open[1] || open[2])) break;
    struct pollfd fds[6];
    int map[6], n = 0;
    for (int i = 0; i < 3; i++) {
      if (!open[i]) continue;
      fds[n] = (struct pollfd){streams[i]->fd, i == 0 ? POLLOUT : POLLIN, 0};
      map[n++] = i;
      fds[n] = (struct pollfd){streams[i]->wake.watch, POLLIN, 0};
      map[n++] = -1 - i;
    }
    int r = poll(fds, n, -1);
    if (r < 0) {
      if (errno == EINTR) continue;
      error = errno;
      break;
    }
    for (int k = 0; k < n && !error; k++) {
      if (!fds[k].revents) continue;
      int i = map[k];
      if (i < 0) {
        open[-1 - i] = 0;
        continue;
      }
      if (!open[i]) continue;
      if (i == 0) {
        ssize_t w = write(streams[0]->fd, input + written, input_size - written);
        if (w >= 0) {
          written += w;
        } else if (errno == EPIPE) {
          open[0] = 0;
        } else if (errno != EAGAIN && errno != EINTR) {
          error = errno;
        }
      } else {
        buffer *b = i == 1 ? &x->out : &x->err;
        for (;;) {
          if ((error = grow(b, 65536))) break;
          ssize_t got = read(streams[i]->fd, b->data + b->size, b->capacity - b->size);
          if (got > 0) {
            b->size += got;
            continue;
          }
          if (got == 0 || (errno == EIO && streams[i]->pty)) {
            open[i] = 0;
          } else if (errno != EAGAIN && errno != EINTR) {
            error = errno;
          }
          break;
        }
      }
    }
  }
  for (int i = 0; i < 3; i++) {
    if (entered[i]) leave(streams[i]);
  }
  return error;
}

EXPORT void chez_process_copy_in(void *to, const void *from, size_t size) {
  memcpy(to, from, size);
}

EXPORT size_t chez_process_exchange_size(exchange *x, int which) {
  return which == 1 ? x->out.size : x->err.size;
}

EXPORT void chez_process_exchange_take(exchange *x, int which, void *into) {
  buffer *b = which == 1 ? &x->out : &x->err;
  if (b->size) memcpy(into, b->data, b->size);
}

EXPORT void chez_process_exchange_free(exchange *x) {
  if (!x) return;
  free(x->out.data);
  free(x->err.data);
  free(x);
}

/* The slave is never opened here, so that the session's end reaches the
   master once the child's copies are gone. */

EXPORT int chez_process_pty_open(int rows, int columns, int x, int y, int *out, char *name,
                                 size_t name_size) {
  int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
  if (master < 0) return errno;
  if (grantpt(master) < 0 || unlockpt(master) < 0 || ptsname_r(master, name, name_size) != 0) {
    int e = errno;
    close(master);
    return e;
  }
  struct winsize size = {(unsigned short)rows, (unsigned short)columns, (unsigned short)x,
                         (unsigned short)y};
  int held;
  int error = sys_pty_set_size(master, name, &size, &held);
  if (error) {
    close(master);
    return error;
  }
  int writer = fcntl(master, F_DUPFD_CLOEXEC, 0);
  if (writer < 0 || set_nonblocking(master) < 0) {
    int e = errno;
    close(master);
    close_fd(writer);
    close_fd(held);
    return e;
  }
  out[0] = master;
  out[1] = writer;
  out[2] = held;
  return 0;
}

EXPORT int chez_process_pty_resize(stream *s, int rows, int columns, int x, int y) {
  if (!enter(s)) return EBADF;
  struct winsize size = {(unsigned short)rows, (unsigned short)columns, (unsigned short)x,
                         (unsigned short)y};
  int r = ioctl(s->fd, TIOCSWINSZ, &size) < 0 ? errno : 0;
  leave(s);
  return r;
}

EXPORT int chez_process_pty_size(stream *s, int *out) {
  if (!enter(s)) return EBADF;
  struct winsize size;
  int r = ioctl(s->fd, TIOCGWINSZ, &size) < 0 ? errno : 0;
  leave(s);
  if (!r) {
    out[0] = size.ws_row;
    out[1] = size.ws_col;
    out[2] = size.ws_xpixel;
    out[3] = size.ws_ypixel;
  }
  return r;
}

EXPORT int chez_process_pty_foreground(stream *s) {
  if (!enter(s)) return -EBADF;
  pid_t g = tcgetpgrp(s->fd);
  int r = g < 0 ? -errno : g;
  leave(s);
  return r;
}

/* glibc's strerror_r returns the message, which need not be in the
   buffer; the POSIX one returns 0 and fills the buffer. */
static const char *message_of(char *returned, char *buffer) {
  (void)buffer;
  return returned;
}

static const char *message_in(int returned, char *buffer) {
  (void)returned;
  return buffer;
}

EXPORT void chez_process_strerror(int e, char *into, size_t size) {
  char message[256] = "";
  snprintf(into, size, "%s",
           _Generic(strerror_r(e, message, sizeof message), char *: message_of, default: message_in)(
               strerror_r(e, message, sizeof message), message));
}

EXPORT char **chez_process_environ(void) {
  return sys_environ();
}
