// Included by source/safe_file.cpp with -DSAFE_FILE_TEST: its file calls go to libfat on the image in main.cpp.
#pragma once
#define ATTR_ARCHIVE 0x20
int t_open(const char *path, int flags, int mode = 0);
ssize_t t_write(int fd, const void *p, size_t n);
ssize_t t_read(int fd, void *p, size_t n);
int t_close(int fd);
int t_stat(const char *path, struct stat *st);
int t_unlink(const char *path);
int t_ftruncate(int fd, off_t n);
int t_fsync(int fd);
int t_setAttr(const char *path, unsigned attr);
extern "C" time_t t_time(time_t *);
#define open(...) t_open(__VA_ARGS__)
#define write(...) t_write(__VA_ARGS__)
#define read(...) t_read(__VA_ARGS__)
#define close(fd) t_close(fd)
#define stat(p, s) t_stat(p, s)
#define unlink(p) t_unlink(p)
#define ftruncate(f, n) t_ftruncate(f, n)
#define fsync(f) t_fsync(f)
#define time(p) t_time(p)
#define FAT_setAttr(p, a) t_setAttr(p, a)
#define printf(...) ((void)0)
