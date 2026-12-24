#include <crt_externs.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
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
