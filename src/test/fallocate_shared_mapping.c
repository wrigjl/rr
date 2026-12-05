/* -*- Mode: C; tab-width: 8; c-basic-offset: 2; indent-tabs-mode: nil; -*- */

/* Use the 64-bit fallocate in the 32-bit build. */
#define _FILE_OFFSET_BITS 64

#include "util.h"

/* Check that replay reproduces fallocate()'s effect on shared mappings. */

#define FILE_PAGES 4
#define MAP_PAGES 6

static size_t page_size;

/* Reset the file to FILE_PAGES pages, page i filled with 0x10 + i. */
static void reset(int fd, volatile unsigned char* p) {
  int i;
  test_assert(0 == ftruncate(fd, 0));
  test_assert(0 == ftruncate(fd, FILE_PAGES * page_size));
  for (i = 0; i < FILE_PAGES; ++i) {
    memset((void*)(p + i * page_size), 0x10 + i, page_size);
  }
}

static void check_page(volatile unsigned char* p, unsigned char expect) {
  size_t i;
  for (i = 0; i < page_size; ++i) {
    test_assert(p[i] == expect);
  }
}

static void run(int fd, volatile unsigned char* p, const char* what,
                const char* name, int mode, int offset_pages, int len_pages,
                const unsigned char* expect, int expect_pages) {
  struct stat st;
  int i;

  reset(fd, p);
  if (fallocate(fd, mode, offset_pages * page_size, len_pages * page_size)) {
    test_assert(errno == EOPNOTSUPP);
    atomic_printf("%s %s: not supported\n", what, name);
    return;
  }
  test_assert(0 == fstat(fd, &st));
  atomic_printf("%s %s: pages=%d", what, name, (int)(st.st_size / page_size));
  for (i = 0; i < st.st_size / (off_t)page_size && i < MAP_PAGES; ++i) {
    atomic_printf(" %02x", p[i * page_size]);
  }
  atomic_puts("");
  test_assert(st.st_size == (off_t)(expect_pages * page_size));
  for (i = 0; i < expect_pages; ++i) {
    check_page(p + i * page_size, expect[i]);
  }
}

static void test_fd(int fd, const char* what) {
  const int keep = FALLOC_FL_KEEP_SIZE;
  volatile unsigned char* p;

  test_assert(0 == ftruncate(fd, FILE_PAGES * page_size));
  p = mmap(NULL, MAP_PAGES * page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
           0);
  test_assert(p != MAP_FAILED);

  run(fd, p, what, "punch_hole", FALLOC_FL_PUNCH_HOLE | keep, 1, 1,
      (const unsigned char[]){ 0x10, 0, 0x12, 0x13 }, 4);
  run(fd, p, what, "zero_range", FALLOC_FL_ZERO_RANGE, 1, 1,
      (const unsigned char[]){ 0x10, 0, 0x12, 0x13 }, 4);
  run(fd, p, what, "zero_range_extend", FALLOC_FL_ZERO_RANGE, 3, 2,
      (const unsigned char[]){ 0x10, 0x11, 0x12, 0, 0 }, 5);
  run(fd, p, what, "zero_range_keep", FALLOC_FL_ZERO_RANGE | keep, 3, 2,
      (const unsigned char[]){ 0x10, 0x11, 0x12, 0 }, 4);
  run(fd, p, what, "collapse_range", FALLOC_FL_COLLAPSE_RANGE, 1, 1,
      (const unsigned char[]){ 0x10, 0x12, 0x13 }, 3);
  run(fd, p, what, "insert_range", FALLOC_FL_INSERT_RANGE, 1, 1,
      (const unsigned char[]){ 0x10, 0, 0x11, 0x12, 0x13 }, 5);
  run(fd, p, what, "allocate_extend", 0, 4, 2,
      (const unsigned char[]){ 0x10, 0x11, 0x12, 0x13, 0, 0 }, 6);

  /* A hole that isn't page-aligned zeroes parts of two pages. */
  reset(fd, p);
  test_assert(0 == fallocate(fd, FALLOC_FL_PUNCH_HOLE | keep, page_size / 2,
                             page_size));
  atomic_printf("%s partial_punch_hole: %02x %02x %02x %02x\n", what, p[0],
                p[page_size / 2], p[page_size], p[page_size + page_size / 2]);
  test_assert(p[page_size / 2 - 1] == 0x10 && p[page_size / 2] == 0 &&
              p[page_size + page_size / 2 - 1] == 0 &&
              p[page_size + page_size / 2] == 0x11);

  test_assert(0 == munmap((void*)p, MAP_PAGES * page_size));
  test_assert(0 == close(fd));
}

int main(void) {
  int fd;

  page_size = sysconf(_SC_PAGESIZE);

  fd = syscall(RR_memfd_create, "fallocate_shared_mapping", 0);
  if (fd < 0 && errno == ENOSYS) {
    atomic_puts("SYS_memfd_create not supported on this kernel");
  } else {
    test_assert(fd >= 0);
    test_fd(fd, "memfd");
  }

  /* Filesystems such as ext4 and xfs support more modes than tmpfs. */
  fd = open("fallocate_shared_mapping.tmp", O_RDWR | O_CREAT | O_EXCL, 0600);
  test_assert(fd >= 0);
  test_assert(0 == unlink("fallocate_shared_mapping.tmp"));
  test_fd(fd, "file");

  atomic_puts("EXIT-SUCCESS");
  return 0;
}
