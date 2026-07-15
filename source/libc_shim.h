/* libc_shim.h -- bionic-compatible libc wrappers for libchange.so
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#ifndef __LIBC_SHIM_H__
#define __LIBC_SHIM_H__

#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stddef.h>

// fill the bionic-compatible _ctype_ table; call once before the engine runs
void libc_shim_init(void);

// bionic _ctype_ classification table (indexed as _ctype_[c+1]) and the pointer
// variable the `_ctype_` symbol resolves to (bionic's _ctype_ is a const char*)
extern unsigned char g_ctype[257];
extern const unsigned char *g_ctype_ptr;

// bionic stack-protector globals (imported as a data symbol + a fail routine)
extern uintptr_t __stack_chk_guard_val;
void __stack_chk_fail_fake(void);

// fortify (_chk) wrappers -- ignore the object-size argument(s)
void *__memcpy_chk_fake(void *dst, const void *src, size_t n, size_t dstlen);
void *__memmove_chk_fake(void *dst, const void *src, size_t n, size_t dstlen);
char *__strcat_chk_fake(char *dst, const char *src, size_t dstlen);
char *__strcpy_chk_fake(char *dst, const char *src, size_t dstlen);
char *__strncpy_chk2_fake(char *dst, const char *src, size_t n, size_t dstlen, size_t srclen);
size_t __strlen_chk_fake(const char *s, size_t slen);
char *__strchr_chk_fake(const char *s, int c, size_t slen);
char *__strrchr_chk_fake(const char *s, int c, size_t slen);
int __vsnprintf_chk_fake(char *s, size_t maxlen, int flag, size_t slen, const char *fmt, va_list va);
int __vsprintf_chk_fake(char *s, int flag, size_t slen, const char *fmt, va_list va);

// misc bionic
int __system_property_get_fake(const char *name, char *value);
unsigned long getauxval_fake(unsigned long type);
int gettid_fake(void);
long syscall_fake(long number, ...);
void sincosf_fake(float x, float *s, float *c);
void android_set_abort_message_fake(const char *msg);
int posix_memalign_fake(void **out, size_t align, size_t size);
int __android_log_print_fake(int prio, const char *tag, const char *fmt, ...);
int __android_log_write_fake(int prio, const char *tag, const char *text);

// wall clock (newlib's clock_gettime fails on Switch; back gettimeofday ourselves)
int gettimeofday_fake(void *tv, void *tz);

// dynamic loader (self + libc/GL symbol resolution)
void *dlopen_fake(const char *name, int flags);
void *dlsym_fake(void *handle, const char *name);
int dlclose_fake(void *handle);
char *dlerror_fake(void);

// trivial POSIX stubs the engine references but that do nothing useful on Switch
int system_fake(const char *cmd);
int socket_fake(int a, int b, int c);
int connect_fake(int a, const void *b, unsigned c);
int ioctl_fake(int fd, unsigned long req, ...);
int getuid_fake(void);
void *signal_fake(int sig, void *h);
int sigaction_fake(int sig, const void *act, void *old);

// open wrapper used to migrate files from /switch into the NRO folder
int open_fake(const char *path, int flags, ...);

// stdio over fake __sF
extern uint8_t fake_sF[3][0x100];
FILE *fopen_fake(const char *path, const char *mode);
FILE *freopen_fake(const char *path, const char *mode, FILE *f);
size_t fwrite_fake(const void *ptr, size_t size, size_t n, FILE *f);
size_t fread_fake(void *ptr, size_t size, size_t n, FILE *f);
int fputc_fake(int c, FILE *f);
int fputs_fake(const char *s, FILE *f);
int fgetc_fake(FILE *f);
char *fgets_fake(char *s, int n, FILE *f);
int fflush_fake(FILE *f);
int fclose_fake(FILE *f);
int fseek_fake(FILE *f, long off, int whence);
long ftell_fake(FILE *f);
int feof_fake(FILE *f);
int ferror_fake(FILE *f);
void clearerr_fake(FILE *f);
int fileno_fake(FILE *f);
int fprintf_fake(FILE *f, const char *fmt, ...);
int vfprintf_fake(FILE *f, const char *fmt, va_list va);
int fscanf_fake(FILE *f, const char *fmt, ...);
int setvbuf_fake(FILE *f, char *buf, int mode, size_t size);

// pthread rwlocks (bionic zero-inits the opaque type inline)
int pthread_rwlock_rdlock_fake(void **rw);
int pthread_rwlock_wrlock_fake(void **rw);
int pthread_rwlock_unlock_fake(void **rw);

#endif
