#define _GNU_SOURCE
#include <dlfcn.h>
#include <string.h>
#include <unistd.h>

/* Preloaded into a test's own Chez, so that looking a program up in PATH
   stalls as it would on a hung file system. glibc's loader takes the
   preloaded definition of access; macOS's takes only an interposing
   section. */
#ifdef __APPLE__
static int slow_access(const char *path, int mode) {
  if (strstr(path, "/slow-path/")) sleep(1);
  return access(path, mode);
}

__attribute__((used)) static const struct {
  const void *replacement, *replaced;
} interposers[] __attribute__((section("__DATA,__interpose"))) = {
    {(const void *)slow_access, (const void *)access}};
#else
int access(const char *path, int mode) {
  static int (*real)(const char *, int);
  if (!real) real = (int (*)(const char *, int))dlsym(RTLD_NEXT, "access");
  if (strstr(path, "/slow-path/")) sleep(1);
  return real(path, mode);
}
#endif
