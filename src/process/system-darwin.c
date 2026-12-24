#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <string.h>
#include <sys/event.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include "system.h"

static int set_cloexec(int fd) {
  return fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ? errno : 0;
}

static void close_both(int fds[2]) {
  close(fds[0]);
  close(fds[1]);
}

/* XNU refuses a signal to a group whose members are all zombies, or are
   ending and not zombies yet, with EPERM, the answer it also gives for a
   member of another user; the process table tells them apart. */
int sys_signal_group(pid_t group, int signal) {
  if (kill(-group, signal) == 0) return 0;
  int error = errno;
  if (error != EPERM) return error;
  int name[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PGRP, group};
  size_t size = 0;
  if (sysctl(name, 4, NULL, &size, NULL, 0) < 0) return error;
  struct kinfo_proc *members = malloc(size);
  if (!members) return error;
  if (sysctl(name, 4, members, &size, NULL, 0) < 0) {
    free(members);
    return error;
  }
  size_t count = size / sizeof *members;
  int ended = 1;
  for (size_t i = 0; i < count; i++)
    if (members[i].kp_proc.p_stat != SZOMB && !(members[i].kp_proc.p_flag & P_WEXIT)) ended = 0;
  free(members);
  if (count == 0) return ESRCH;
  return ended ? 0 : error;
}

int sys_pipe(int fds[2]) {
  if (pipe(fds) < 0) return errno;
  int error = set_cloexec(fds[0]);
  if (!error) error = set_cloexec(fds[1]);
  if (error) close_both(fds);
  return error;
}

int sys_wake_open(wake *w) {
  int fds[2];
  int error = sys_pipe(fds);
  if (error) return error;
  if (fcntl(fds[0], F_SETFL, O_NONBLOCK) < 0 || fcntl(fds[1], F_SETFL, O_NONBLOCK) < 0) {
    error = errno;
    close_both(fds);
    return error;
  }
  w->watch = fds[0];
  w->signal = fds[1];
  return 0;
}

void sys_wake_signal(const wake *w) {
  char one = 1;
  ssize_t ignored = write(w->signal, &one, 1);
  (void)ignored;
}

void sys_wake_close(const wake *w) {
  close(w->watch);
  close(w->signal);
}

/* A shared library cannot refer to environ. */
char **sys_environ(void) {
  return *_NSGetEnviron();
}

/* XNU refuses a size on the master until a slave is open, and clears it
   whenever the slave is opened while no one holds it, so the slave is held
   and given to the first child. */
int sys_pty_set_size(int master, const char *name, const struct winsize *size, int *held) {
  int slave = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC);
  if (slave < 0) return errno;
  if (ioctl(master, TIOCSWINSZ, size) < 0) {
    int error = errno;
    close(slave);
    return error;
  }
  *held = slave;
  return 0;
}

/* The kqueue is the pidfd's counterpart: readable once the child ends, and
   polling it collects nothing, so every waiting thread wakes. A child that
   has already ended cannot be registered, so a user event, already
   triggered, makes the queue readable instead. */
static int watch(pid_t pid, int *handle) {
  int kq = kqueue();
  if (kq < 0) return errno;
  struct kevent change;
  EV_SET(&change, pid, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, NULL);
  if (kevent(kq, &change, 1, NULL, 0, NULL) < 0) {
    int error = errno;
    if (error == ESRCH) {
      EV_SET(&change, 0, EVFILT_USER, EV_ADD, NOTE_TRIGGER, 0, NULL);
      error = kevent(kq, &change, 1, NULL, 0, NULL) < 0 ? errno : 0;
    }
    if (error) {
      close(kq);
      return error;
    }
  }
  *handle = kq;
  return 0;
}

static void end(pid_t pid) {
  kill(pid, SIGKILL);
  while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
}

/* Under POSIX_SPAWN_CLOEXEC_DEFAULT only descriptors that a file action
   names reach the child, so an inherited standard stream must be named;
   naming one that is closed fails the spawn, where Linux leaves it closed. */
static int spawn(const spec *s, const char *path, char **envp, int pipes[3][2], pid_t *pid) {
  posix_spawn_file_actions_t actions;
  posix_spawnattr_t attributes;
  int error = posix_spawn_file_actions_init(&actions);
  if (error) return error;
  if ((error = posix_spawnattr_init(&attributes))) {
    posix_spawn_file_actions_destroy(&actions);
    return error;
  }
  error = spawn_stdio_actions(s, pipes, &actions);
  for (int i = 0; i < 3 && !error; i++) {
    if (s->kind[i] == STDIO_INHERIT && fcntl(i, F_GETFD) >= 0)
      error = posix_spawn_file_actions_addinherit_np(&actions, i);
  }
  if (!error && s->directory) error = posix_spawn_file_actions_addchdir_np(&actions, s->directory);
  if (!error) error = spawn_attributes(s, &attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
  if (!error) error = posix_spawn(pid, path, &actions, &attributes, s->argv, envp);
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attributes);
  return error;
}

static int move_to(int from, int to) {
  if (from == to) return fcntl(to, F_SETFD, 0);
  return dup2(from, to);
}

/* Runs in the child of a fork in a threaded process, so it makes only
   async-signal-safe calls, on values made before the fork. */
static void start_child(const spec *s, const char *path, char **envp, int pipes[3][2], int report, int go) {
  if (s->session || s->pty) {
    setsid();
  } else if (s->group >= 0) {
    setpgid(0, s->group);
  }
  int failed = 0;
  if (s->pty) {
    int slave = s->pty_slave >= 0 ? s->pty_slave : open(s->pty, O_RDWR);
    if (slave < 0 || move_to(slave, 0) < 0) failed = 1;
    if (slave > 0) close(slave);
    /* Opening the slave may already have made it the controlling
       terminal. */
    if (!failed) ioctl(0, TIOCSCTTY, 0);
  }
  static const int order[3] = {1, 2, 0};
  for (int k = 0; k < 3 && !failed; k++) {
    int i = order[k], r = 0;
    switch (s->kind[i]) {
      case STDIO_INHERIT:
        break;
      case STDIO_NULL: {
        int fd = open("/dev/null", i == 0 ? O_RDONLY : O_WRONLY);
        r = fd < 0 ? -1 : move_to(fd, i);
        if (fd > 2) close(fd);
        break;
      }
      case STDIO_PIPE:
        r = move_to(pipes[i][i == 0 ? 0 : 1], i);
        break;
      case STDIO_FD:
        r = move_to(s->fd[i], i);
        break;
      case STDIO_STDOUT:
        r = move_to(1, 2);
        break;
      case STDIO_PTY:
        if (i != 0) r = move_to(0, i);
        break;
    }
    if (r < 0) failed = 1;
  }
  if (!failed && s->directory && chdir(s->directory) < 0) failed = 1;
  if (!failed) {
    struct sigaction default_action;
    memset(&default_action, 0, sizeof default_action);
    default_action.sa_handler = SIG_DFL;
    for (int signal = 1; signal < NSIG; signal++) {
      if (signal != SIGKILL && signal != SIGSTOP) sigaction(signal, &default_action, NULL);
    }
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
    char ignored;
    while (read(go, &ignored, 1) < 0 && errno == EINTR) {}
    for (int fd = getdtablesize() - 1; fd > 2; fd--) {
      if (fd != report) close(fd);
    }
    execve(path, s->argv, envp);
  }
  int error = errno;
  ssize_t ignored = write(report, &error, sizeof error);
  (void)ignored;
  _exit(127);
}

/* XNU runs posix_spawn's file actions before POSIX_SPAWN_SETSID, so a
   slave opened by a file action is opened outside the new session and
   never becomes its controlling terminal. A relative program with a
   directory takes this path too: posix_spawn has been seen to report a
   false ENOENT for it. The child writes its errno to a close-on-exec pipe
   if it fails before the exec, so a failure is the spawn's, as with
   posix_spawn.
   The child execs only once the parent has closed its copy of a held
   slave: the last close of a slave waits for the master to read what the
   child wrote, which a parent closing its own copy cannot wait for, so
   the last close must be the child's. */
static int fork_spawn(spec *s, const char *path, char **envp, int pipes[3][2], pid_t *pid) {
  int report[2], go[2];
  int error = sys_pipe(report);
  if (error) return error;
  if ((error = sys_pipe(go))) {
    close_both(report);
    return error;
  }
  sigset_t all, old;
  sigfillset(&all);
  pthread_sigmask(SIG_SETMASK, &all, &old);
  pid_t child = fork();
  if (child == 0) start_child(s, path, envp, pipes, report[1], go[0]);
  error = child < 0 ? errno : 0;
  pthread_sigmask(SIG_SETMASK, &old, NULL);
  if (s->pty_slave >= 0) {
    close(s->pty_slave);
    s->pty_slave = -1;
  }
  /* A byte, not the pipe's end: a child forked meanwhile on another
     thread holds a copy of this pipe until it execs. */
  if (!error) {
    ssize_t ignored = write(go[1], "", 1);
    (void)ignored;
  }
  close(go[0]);
  close(go[1]);
  close(report[1]);
  if (!error) {
    int child_error;
    size_t got = 0;
    while (got < sizeof child_error) {
      ssize_t n = read(report[0], (char *)&child_error + got, sizeof child_error - got);
      if (n > 0) {
        got += n;
      } else if (n == 0 || errno != EINTR) {
        break;
      }
    }
    if (got == sizeof child_error) {
      error = child_error;
      while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
    } else {
      *pid = child;
    }
  }
  close(report[0]);
  return error;
}

int sys_launch(spec *s, const char *path, char **envp, int pipes[3][2], pid_t *pid, int *handle) {
  *pid = -1;
  int error = s->pty || (path[0] != '/' && s->directory)
                  ? fork_spawn(s, path, envp, pipes, pid)
                  : spawn(s, path, envp, pipes, pid);
  if (error) return error;
  /* The child cannot be reaped before this, so its pid is not reused. */
  if ((error = watch(*pid, handle))) {
    end(*pid);
    *pid = -1;
  }
  return error;
}

/* NOTE_EXIT comes before the child is a zombie, so a reap after it waits
   for the status. */
EXPORT int chez_process_reap(int handle, int pid, int block, int *out) {
  (void)handle;
  int status;
  pid_t r;
  do r = waitpid(pid, &status, block ? 0 : WNOHANG);
  while (r < 0 && errno == EINTR);
  if (r < 0) return errno;
  out[0] = 0;
  if (r == 0) return 0;
  if (WIFEXITED(status)) {
    out[0] = 1;
    out[1] = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    out[0] = WCOREDUMP(status) ? 3 : 2;
    out[1] = WTERMSIG(status);
  }
  return 0;
}

/* Signalling by pid is safe from reuse: a pid stays this library's until
   it reaps it, and a reaped process is never signalled. */
EXPORT int chez_process_signal(int handle, int pid, int signal) {
  (void)handle;
  return kill(pid, signal) < 0 ? errno : 0;
}

EXPORT int chez_process_probe(void) {
  int kq = kqueue();
  if (kq < 0) return errno;
  struct kevent change;
  EV_SET(&change, getpid(), EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, NULL);
  int error = kevent(kq, &change, 1, NULL, 0, NULL) < 0 ? errno : 0;
  close(kq);
  return error;
}

EXPORT const char *chez_process_requirement(void) {
  return "macOS 11 or later";
}
