/*
 * macos_decls.h - what the sources use of the headers of macOS, declared as POSIX and Apple have it. For
 * `./build.sh audit cross` away from a Mac: with this in front, and empty files in the place of the headers, clang tells
 * whether the C is right for arm64-apple-macos. It does not tell whether it runs there. On a Mac the real headers are
 * used and this file is not.
 */
#ifndef AAUD_MACOS_DECLS_H
#define AAUD_MACOS_DECLS_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

typedef long long off_t;
typedef long ssize_t, time_t;
typedef unsigned short mode_t;
typedef int dev_t;
typedef unsigned sigset_t;
typedef unsigned long long ino_t;

/* string.h, stdlib.h */
void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);
size_t strlen(const char *);
int strcmp(const char *, const char *);
int strncmp(const char *, const char *, size_t);
char *strchr(const char *, int);
char *strstr(const char *, const char *);
size_t strspn(const char *, const char *);
void *malloc(size_t);
void *calloc(size_t, size_t);
void *realloc(void *, size_t);
void free(void *);
double strtod(const char *, char **);
void exit(int) __attribute__((noreturn));

/* stdio.h */
typedef struct sFILE FILE;
extern FILE *stdinp, *stdoutp, *stderrp;
#define stdin stdinp
#define stdout stdoutp
#define stderr stderrp
#define EOF (-1)
enum { SEEK_SET = 0, SEEK_CUR = 1, SEEK_END = 2 };
int vsnprintf(char *, size_t, const char *, va_list) __attribute__((format(printf, 3, 0)));
int fputs(const char *, FILE *);
int fputc(int, FILE *);
int fflush(FILE *);
FILE *fopen(const char *, const char *);
int fclose(FILE *);
size_t fread(void *, size_t, size_t, FILE *);
size_t fwrite(const void *, size_t, size_t, FILE *);
int ferror(FILE *);
int fseeko(FILE *, off_t, int);
off_t ftello(FILE *);
int remove(const char *);

/* sys/stat.h */
struct stat {
    dev_t st_dev;
    ino_t st_ino;
    mode_t st_mode;
    off_t st_size;
};
#define S_ISREG(m) (((m) & 0170000) == 0100000)
int stat(const char *, struct stat *);
int lstat(const char *, struct stat *);

/* time.h, signal.h, pthread.h */
struct timespec {
    time_t tv_sec;
    long tv_nsec;
};
enum { CLOCK_MONOTONIC = 6 };
int clock_gettime(int, struct timespec *);
int nanosleep(const struct timespec *, struct timespec *);
typedef int sig_atomic_t;
enum { SIGINT = 2, SIGTERM = 15, SIG_SETMASK = 3 };
void (*signal(int, void (*)(int)))(int);
int sigfillset(sigset_t *);
typedef struct pthread_s *pthread_t;
typedef struct pthread_attr_s pthread_attr_t;
int pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **);
pthread_t pthread_self(void);
int pthread_sigmask(int, const sigset_t *, sigset_t *);

/* dlfcn.h */
enum { RTLD_LAZY = 1, RTLD_GLOBAL = 8 };
#define RTLD_DEFAULT ((void *)-2)
void *dlopen(const char *, int);
void *dlsym(void *, const char *);
int dlclose(void *);

#endif
