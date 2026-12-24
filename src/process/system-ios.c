#include <errno.h>
#include <signal.h>

#include "system.h"

EXPORT int chez_process_spawn_support(void) {
  return ENOTSUP;
}

int sys_launch(spec *s, const char *path, char **envp, int pipes[3][2], pid_t *pid, int *handle) {
  (void)s;
  (void)path;
  (void)envp;
  (void)pipes;
  *pid = *handle = -1;
  return ENOTSUP;
}

int sys_signal_group(pid_t group, int signal) {
  return kill(-group, signal) < 0 ? errno : 0;
}

EXPORT int chez_process_probe(void) {
  return 0;
}

EXPORT const char *chez_process_requirement(void) {
  return "iOS";
}
