#ifndef _STDIO_H
#define _STDIO_H
#include <stddef.h>
#include <stdarg.h>
#include <sys/types.h>
#ifdef __cplusplus
extern "C" {
#endif

#define EOF (-1)
#define BUFSIZ 4096
#define FILENAME_MAX 256
#define _IONBF 0
#define _IOLBF 1
#define _IOFBF 2
#ifndef SEEK_SET
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#endif

typedef struct _MOS_FILE FILE;
typedef long fpos_t;
extern FILE* stdin;
extern FILE* stdout;
extern FILE* stderr;

FILE* fopen(const char* path, const char* mode);
FILE* fdopen(int fd, const char* mode);
FILE* freopen(const char* path, const char* mode, FILE* f);
int fclose(FILE* f);
int fflush(FILE* f);
size_t fread(void* buf, size_t size, size_t n, FILE* f);
size_t fwrite(const void* buf, size_t size, size_t n, FILE* f);
int fgetc(FILE* f);
int getc(FILE* f);
int getchar(void);
int ungetc(int c, FILE* f);
char* fgets(char* s, int n, FILE* f);
int fputc(int c, FILE* f);
int putc(int c, FILE* f);
int putchar(int c);
int fputs(const char* s, FILE* f);
int puts(const char* s);
int fseek(FILE* f, long off, int whence);
long ftell(FILE* f);
void rewind(FILE* f);
int feof(FILE* f);
int ferror(FILE* f);
void clearerr(FILE* f);
int fileno(FILE* f);
int setvbuf(FILE* f, char* buf, int mode, size_t size);
void setbuf(FILE* f, char* buf);
int fgetpos(FILE* f, fpos_t* pos);
int fsetpos(FILE* f, const fpos_t* pos);
FILE* tmpfile(void);
ssize_t getline(char** line, size_t* cap, FILE* f);
int remove(const char* path);
int rename(const char* oldp, const char* newp);
void perror(const char* s);

int printf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
int fprintf(FILE* f, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
int sprintf(char* buf, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
int snprintf(char* buf, size_t n, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
int dprintf(int fd, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
int vprintf(const char* fmt, va_list ap);
int vfprintf(FILE* f, const char* fmt, va_list ap);
int vsprintf(char* buf, const char* fmt, va_list ap);
int vsnprintf(char* buf, size_t n, const char* fmt, va_list ap);
int sscanf(const char* s, const char* fmt, ...);
int vsscanf(const char* s, const char* fmt, va_list ap);
int scanf(const char* fmt, ...);
int fscanf(FILE* f, const char* fmt, ...);
int vscanf(const char* fmt, va_list ap);
int vfscanf(FILE* f, const char* fmt, va_list ap);

#ifdef __cplusplus
}
#endif
#endif
