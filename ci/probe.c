#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

extern char **environ;

static int kq;

static void *poller(void *name) {
  struct pollfd p = {kq, POLLIN, 0};
  int n = poll(&p, 1, 5000);
  printf("kqueue poll %s: n=%d revents=%#x errno=%s\n", (char *)name, n, p.revents,
         n < 0 ? strerror(errno) : "-");
  return NULL;
}

static void kqueue_probe(void) {
  pid_t pid = fork();
  if (pid == 0) {
    usleep(300000);
    _exit(3);
  }
  kq = kqueue();
  struct kevent change;
  EV_SET(&change, pid, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, NULL);
  int r = kevent(kq, &change, 1, NULL, 0, NULL);
  printf("kevent register live child: %d %s\n", r, r < 0 ? strerror(errno) : "");
  pthread_t a, b;
  pthread_create(&a, NULL, poller, "thread-a");
  pthread_create(&b, NULL, poller, "thread-b");
  pthread_join(a, NULL);
  pthread_join(b, NULL);
  struct pollfd p = {kq, POLLIN, 0};
  printf("kqueue poll again after both: %d revents=%#x\n", poll(&p, 1, 0), p.revents);
  int status;
  pid_t w = waitpid(pid, &status, 0);
  printf("waitpid: %d exited=%d code=%d\n", (int)w, WIFEXITED(status), WEXITSTATUS(status));
  close(kq);

  pid = fork();
  if (pid == 0) _exit(0);
  usleep(200000);
  kq = kqueue();
  EV_SET(&change, pid, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, NULL);
  r = kevent(kq, &change, 1, NULL, 0, NULL);
  printf("kevent register zombie: %d %s\n", r, r < 0 ? strerror(errno) : "");
  waitpid(pid, &status, 0);
  close(kq);

  kq = kqueue();
  EV_SET(&change, getpid(), EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, NULL);
  r = kevent(kq, &change, 1, NULL, 0, NULL);
  printf("kevent register self: %d %s\n", r, r < 0 ? strerror(errno) : "");
  close(kq);
}

static void pty_probe(void) {
  int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
  printf("posix_openpt O_CLOEXEC: %d %s, FD_CLOEXEC=%d\n", master, master < 0 ? strerror(errno) : "",
         master >= 0 ? (fcntl(master, F_GETFD) & FD_CLOEXEC) : -1);
  if (master < 0) return;
  char name[128];
  grantpt(master);
  unlockpt(master);
  int r = ptsname_r(master, name, sizeof name);
  printf("ptsname_r: %d %s\n", r, name);
  struct winsize size = {33, 101, 0, 0};
  r = ioctl(master, TIOCSWINSZ, &size);
  printf("TIOCSWINSZ on master before slave: %d %s\n", r, r < 0 ? strerror(errno) : "");
  struct winsize got = {0};
  r = ioctl(master, TIOCGWINSZ, &got);
  printf("TIOCGWINSZ on master before slave: %d %s %dx%d\n", r, r < 0 ? strerror(errno) : "", got.ws_row,
         got.ws_col);
  pid_t g = tcgetpgrp(master);
  printf("tcgetpgrp on master, no child: %d %s\n", (int)g, g < 0 ? strerror(errno) : "");
  pid_t pid = fork();
  if (pid == 0) {
    setsid();
    int slave = open(name, O_RDWR);
    int t = ioctl(slave, TIOCSCTTY, 0);
    struct winsize s;
    ioctl(slave, TIOCGWINSZ, &s);
    int tty = open("/dev/tty", O_RDWR);
    char line[128];
    int n = snprintf(line, sizeof line, "child: TIOCSCTTY=%d size=%dx%d /dev/tty=%d\n", t, s.ws_row, s.ws_col,
                     tty >= 0);
    write(slave, line, n);
    usleep(500000);
    _exit(0);
  }
  struct pollfd p = {master, POLLIN, 0};
  r = poll(&p, 1, 5000);
  printf("poll master after child writes: %d revents=%#x\n", r, p.revents);
  char buffer[256];
  ssize_t n = read(master, buffer, sizeof buffer - 1);
  if (n > 0) {
    buffer[n] = 0;
    printf("read: %s", buffer);
  }
  g = tcgetpgrp(master);
  printf("tcgetpgrp on master with child: %d (child %d) %s\n", (int)g, (int)pid, g < 0 ? strerror(errno) : "");
  int status;
  waitpid(pid, &status, 0);
  r = poll(&p, 1, 5000);
  printf("poll master after child exits: %d revents=%#x\n", r, p.revents);
  n = read(master, buffer, sizeof buffer);
  printf("read after exit: %zd %s\n", n, n < 0 ? strerror(errno) : "");
  r = ioctl(master, TIOCGWINSZ, &got);
  printf("TIOCGWINSZ after slave closed: %d %dx%d\n", r, got.ws_row, got.ws_col);
  close(master);
}

static void spawn_probe(void) {
  posix_spawn_file_actions_t actions;
  posix_spawnattr_t attributes;
  posix_spawn_file_actions_init(&actions);
  posix_spawnattr_init(&attributes);
  posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
  for (int i = 0; i < 3; i++)
    if (fcntl(i, F_GETFD) >= 0) posix_spawn_file_actions_addinherit_np(&actions, i);
  int held = open("/dev/null", O_RDONLY);
  printf("held descriptor %d (no FD_CLOEXEC)\n", held);
  fflush(stdout);
  pid_t pid;
  char *argv[] = {"ls", "/dev/fd", NULL};
  int r = posix_spawn(&pid, "/bin/ls", &actions, &attributes, argv, environ);
  printf("spawn ls /dev/fd: %d\n", r);
  fflush(stdout);
  int status;
  waitpid(pid, &status, 0);
  close(held);
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attributes);
}

static void fullfsync_probe(void) {
  char path[] = "/tmp/probe-sync-XXXXXX";
  int fd = mkstemp(path);
  write(fd, "x", 1);
  int r = fcntl(fd, F_FULLFSYNC);
  printf("F_FULLFSYNC on a file: %d %s\n", r, r < 0 ? strerror(errno) : "");
  close(fd);
  unlink(path);
  fd = open("/tmp", O_RDONLY);
  r = fcntl(fd, F_FULLFSYNC);
  printf("F_FULLFSYNC on a folder: %d %s\n", r, r < 0 ? strerror(errno) : "");
  close(fd);
  int p[2];
  pipe(p);
  r = fcntl(p[0], F_FULLFSYNC);
  printf("F_FULLFSYNC on a pipe: %d %s\n", r, r < 0 ? strerror(errno) : "");
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  struct rlimit l;
  getrlimit(RLIMIT_NOFILE, &l);
  printf("RLIMIT_NOFILE soft=%llu hard=%llu\n", (unsigned long long)l.rlim_cur, (unsigned long long)l.rlim_max);
  kqueue_probe();
  pty_probe();
  spawn_probe();
  fullfsync_probe();
  return 0;
}
