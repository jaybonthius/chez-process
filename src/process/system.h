#ifndef CHEZ_PROCESS_SYSTEM_H
#define CHEZ_PROCESS_SYSTEM_H

#include <spawn.h>
#include <stddef.h>
#include <sys/types.h>

#define EXPORT __attribute__((visibility("default")))

enum { STDIO_INHERIT, STDIO_NULL, STDIO_PIPE, STDIO_FD, STDIO_STDOUT, STDIO_PTY };

/* A spec gathers what Scheme passes, one call each, so that no call needs
   more than a few arguments. */
typedef struct {
  char **argv;
  size_t argc, arg_capacity;
  char **envp;
  size_t envc, env_capacity;
  int inherit_environment;
  char *directory;
  char *program;
  char *pty;
  int pty_slave;
  int kind[3], fd[3];
  int session;
  int group;
  int result[5];
} spec;

/* Each returns 0 or an errno unless it says otherwise. */

typedef struct {
  int watch, signal;
} wake;
int sys_wake_open(wake *w);
void sys_wake_signal(const wake *w);
void sys_wake_close(const wake *w);

/* Both ends close-on-exec. */
int sys_pipe(int fds[2]);

char **sys_environ(void);

/* Sets a new pty's size; held is a descriptor of the slave the pty must
   keep open, and give the first child spawned onto it, or -1. */
struct winsize;
int sys_pty_set_size(int master, const char *name, const struct winsize *size, int *held);

/* Signals every member of a group, a zombie as Linux does, to no effect. */
int sys_signal_group(pid_t group, int signal);

/* Starts the resolved program with the child's ends of the pipes, and
   gives its pid and the descriptor that becomes readable when it ends. */
int sys_launch(spec *s, const char *path, char **envp, int pipes[3][2], pid_t *pid, int *handle);

/* 0 where the system starts programs, or the errno it refuses them with. */
EXPORT int chez_process_spawn_support(void);

int spawn_stdio_actions(const spec *s, int pipes[3][2], posix_spawn_file_actions_t *actions);
int spawn_attributes(const spec *s, posix_spawnattr_t *attributes, short flags);

#endif
