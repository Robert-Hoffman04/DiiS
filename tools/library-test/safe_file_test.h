// Included by source/safe_file.cpp with -DSAFE_FILE_TEST: its calls that write count down to a power cut (main.cpp, cut()).
// A file that was emptied and not closed yet has 0 bytes on the card then, as libfat leaves it (tools/save-test checks that with the real one).
#pragma once
#include <utime.h>
#define ATTR_ARCHIVE 0x20
int c_open(const char *path, int flags, int mode = 0);
ssize_t c_write(int fd, const void *p, size_t n);
int c_close(int fd);
int c_unlink(const char *path);
#define open(...) c_open(__VA_ARGS__)
#define write(...) c_write(__VA_ARGS__)
#define close(fd) c_close(fd)
#define unlink(p) c_unlink(p)
#define FAT_setAttr(p, a) 0
