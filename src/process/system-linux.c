#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
/* glibc declares P_PIDFD only from 2.36, and as an enumerator, which
   #ifndef cannot test; the value is the kernel's, which glibc passes
   through. */
#ifdef __GLIBC__
#if !__GLIBC_PREREQ(2, 36)
#include <linux/wait.h>
#endif
#else
#include <dirent.h>
#include <stdlib.h>
#endif
#include <unistd.h>

#include "system.h"

extern char **environ;

#ifdef __GLIBC__
#define add_close_from posix_spawn_file_actions_addclosefrom_np
#else
/* musl has no closefrom action. Its close action passes over a descriptor
   that is not open, so some beyond the highest open one are closed too,
   for those another thread opens meanwhile. */
static int add_close_from(posix_spawn_file_actions_t *actions, int from) {
  DIR *open_ones = opendir("/proc/self/fd");
  if (!open_ones) return errno;
  int highest = from, error = 0;
  struct dirent *entry;
  while ((entry = readdir(open_ones))) {
    int fd = atoi(entry->d_name);
    if (fd > highest) highest = fd;
  }
  closedir(open_ones);
  for (int fd = from; !error && fd <= highest + 64; fd++)
    error = posix_spawn_file_actions_addclose(actions, fd);
  return error;
}
#endif

int sys_wake_open(wake *w) {
  int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (fd < 0) return errno;
  w->watch = w->signal = fd;
  return 0;
}

void sys_wake_signal(const wake *w) {
  uint64_t one = 1;
  ssize_t ignored = write(w->signal, &one, sizeof one);
  (void)ignored;
}

void sys_wake_close(const wake *w) {
  close(w->watch);
}

EXPORT int chez_process_spawn_support(void) {
  return 0;
}

int sys_signal_group(pid_t group, int signal) {
  return kill(-group, signal) < 0 ? errno : 0;
}

int sys_pipe(int fds[2]) {
  return pipe2(fds, O_CLOEXEC) < 0 ? errno : 0;
}

char **sys_environ(void) {
  return environ;
}

int sys_pty_set_size(int master, const char *name, const struct winsize *size, int *held) {
  (void)name;
  *held = -1;
  return ioctl(master, TIOCSWINSZ, size) < 0 ? errno : 0;
}

typedef int (*pidfd_spawn_function)(int *, const char *, const posix_spawn_file_actions_t *,
                                    const posix_spawnattr_t *, char *const[], char *const[]);
typedef pid_t (*pidfd_getpid_function)(int);

/* Found at run time, so that the shared object also loads on a glibc older
   than 2.39, which first had pidfd_spawn. The lookup names libc's handle:
   RTLD_DEFAULT would resolve by the caller's address, which a tail call or
   a constructor run by the dynamic loader makes the loader's own. */
static pidfd_spawn_function pidfd_spawn_entry;
static pidfd_getpid_function pidfd_getpid_entry;
static pthread_once_t pidfd_spawn_once = PTHREAD_ONCE_INIT;

static void find_pidfd_spawn(void) {
  void *libc = dlopen("libc.so.6", RTLD_NOW | RTLD_NOLOAD);
  if (!libc) return;
  pidfd_spawn_function spawn = (pidfd_spawn_function)dlsym(libc, "pidfd_spawn");
  pidfd_getpid_function getpid_of = (pidfd_getpid_function)dlsym(libc, "pidfd_getpid");
  if (spawn && getpid_of) {
    pidfd_spawn_entry = spawn;
    pidfd_getpid_entry = getpid_of;
  }
  dlclose(libc);
}

EXPORT int chez_process_uses_pidfd_spawn(void) {
  pthread_once(&pidfd_spawn_once, find_pidfd_spawn);
  return pidfd_spawn_entry != NULL;
}

static int pidfd_open(pid_t pid) {
  return (int)syscall(SYS_pidfd_open, pid, 0);
}

/* glibc applies setsid before the file actions, so the slave a file action
   opens becomes the child's controlling terminal. */
int sys_launch(spec *s, const char *path, char **envp, int pipes[3][2], pid_t *pid, int *handle) {
  posix_spawn_file_actions_t actions;
  posix_spawnattr_t attributes;
  int error = posix_spawn_file_actions_init(&actions);
  if (error) return error;
  if ((error = posix_spawnattr_init(&attributes))) {
    posix_spawn_file_actions_destroy(&actions);
    return error;
  }
  error = spawn_stdio_actions(s, pipes, &actions);
  if (!error) error = add_close_from(&actions, 3);
  if (!error && s->directory) error = posix_spawn_file_actions_addchdir_np(&actions, s->directory);
  if (!error) error = spawn_attributes(s, &attributes, 0);

  *pid = -1;
  int pidfd = -1;
  if (!error) {
    pthread_once(&pidfd_spawn_once, find_pidfd_spawn);
    if (pidfd_spawn_entry) {
      error = pidfd_spawn_entry(&pidfd, path, &actions, &attributes, s->argv, envp);
      if (!error && (*pid = pidfd_getpid_entry(pidfd)) < 0) {
        error = errno;
        siginfo_t info;
        syscall(SYS_pidfd_send_signal, pidfd, SIGKILL, NULL, 0);
        while (waitid(P_PIDFD, pidfd, &info, WEXITED) < 0 && errno == EINTR) {}
        close(pidfd);
        pidfd = -1;
      }
    } else {
      error = posix_spawn(pid, path, &actions, &attributes, s->argv, envp);
      /* The child cannot be reaped before this, so its pid is not reused. A
         child no pidfd can follow is ended here rather than left a zombie. */
      if (!error && (pidfd = pidfd_open(*pid)) < 0) {
        error = errno;
        kill(*pid, SIGKILL);
        while (waitpid(*pid, NULL, 0) < 0 && errno == EINTR) {}
      }
    }
  }
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attributes);
  *handle = pidfd;
  return error;
}

/* A pidfd becomes readable only once the child is a zombie, so a reap
   never needs to wait. */
EXPORT int chez_process_reap(int pidfd, int pid, int block, int *out) {
  (void)pid;
  (void)block;
  siginfo_t info;
  memset(&info, 0, sizeof info);
  int r;
  do r = waitid(P_PIDFD, pidfd, &info, WEXITED | WNOHANG);
  while (r < 0 && errno == EINTR);
  if (r < 0) return errno;
  switch (info.si_code) {
    case CLD_EXITED: out[0] = 1; break;
    case CLD_KILLED: out[0] = 2; break;
    case CLD_DUMPED: out[0] = 3; break;
    default: out[0] = 0; break;
  }
  if (info.si_pid == 0) out[0] = 0;
  out[1] = info.si_status;
  return 0;
}

EXPORT int chez_process_signal(int pidfd, int pid, int signal) {
  (void)pid;
  return syscall(SYS_pidfd_send_signal, pidfd, signal, NULL, 0) < 0 ? errno : 0;
}

/* Probing what the library needs from the kernel, so that an old one fails
   when the library loads rather than at the first spawn. */
EXPORT int chez_process_probe(void) {
  int fd = pidfd_open(getpid());
  if (fd < 0) return errno;
  siginfo_t info;
  /* Linux before 5.4 does not know P_PIDFD and says EINVAL; a later one
     says ECHILD, since this process is not its own child. */
  int r = waitid(P_PIDFD, fd, &info, WEXITED | WNOHANG);
  int e = r < 0 && errno != ECHILD ? errno : 0;
  close(fd);
  return e;
}

EXPORT const char *chez_process_requirement(void) {
#ifdef __GLIBC__
  return "Linux 5.4 or later with glibc 2.34 or later";
#else
  return "Linux 5.4 or later";
#endif
}
