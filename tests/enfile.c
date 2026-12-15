/* LD_PRELOAD for tests/fd-limit: a system file table that is full from descriptor ENFILE_AT on. An
 * open that would return one at or past it fails with ENFILE, as on a system out of open files. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <sys/types.h>
#include <stdlib.h>
#include <unistd.h>

static int limited(const char *real, int dirfd, const char *path, int flags, mode_t mode) {
        int (*f)(int, const char *, int, ...) = dlsym(RTLD_NEXT, real);
        int fd = f(dirfd, path, flags, mode);

        if (fd >= atoi(getenv("ENFILE_AT"))) {
                close(fd);
                errno = ENFILE;
                return -1;
        }
        return fd;
}

int openat(int dirfd, const char *path, int flags, mode_t mode) {
        return limited("openat", dirfd, path, flags, mode);
}

int openat64(int dirfd, const char *path, int flags, mode_t mode) {
        return limited("openat64", dirfd, path, flags, mode);
}

/* what openat is with _FORTIFY_SOURCE */
int __openat_2(int dirfd, const char *path, int flags) {
        return limited("openat", dirfd, path, flags, 0);
}
