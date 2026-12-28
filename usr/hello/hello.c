/*
 * hello -- demo standard C program for BradypOS, built only through
 * bradypos_add_standard_program() (cmake/BradyposProgram.cmake) against
 * the pure-cmake newlib build.
 *
 * Exercises, in order:
 *   1. printf() to stdout -> newlib stdio -> _write -> terminal service
 *      -> pl011 -> UART0.
 *   2. Reading /etc/motd.txt from the romfs via the VFS, using the
 *      POSIX open/read/write calls (no stdio FILE allocation).
 *   3. Dynamic memory: malloc via mmap from root's page allocator
 *      (ROOT_ALLOC_MEM grant protocol), snprintf into the buffer,
 *      printf it, free it.
 *   4. The standard C FILE API (fopen/fgets) on /etc/version.
 *
 * NOTE on memory: malloc works on BradypOS (root's ROOT_ALLOC_MEM
 * grant-item reply is delivered by the kernel's copy_payload as two MR
 * words; no MMU, so item-word delivery is the entire implementable
 * semantics -- see lib/newlib-bradypos/memory.c and AGENTS.md). Phases 1
 * and 2 nevertheless demonstrate the malloc-free low-level APIs
 * (setvbuf with a static buffer, open/read instead of fopen); phases 3
 * and 4 exercise malloc and the stdio FILE API directly.
 */

#include <_newlib_version.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(void)
{
    /* Line-buffered stdout on a static buffer: no malloc before the
     * explicit mmap exercise below (newlib would otherwise allocate the
     * stdio buffer on the first printf). */
    static char stdout_buf[256];
    setvbuf(stdout, stdout_buf, _IOLBF, sizeof(stdout_buf));

    printf("hello: standard C program on BradypOS, newlib %s\n",
           _NEWLIB_VERSION);

    /* Phase 2: read /etc/motd.txt via the VFS (POSIX open/read, no FILE
     * allocation) and echo it to stdout. */
    const int fd = open("/etc/motd.txt", O_RDONLY);
    if (fd < 0)
    {
        printf("hello: open /etc/motd.txt failed, errno=%d\n", errno);
    }
    else
    {
        char buf[128];
        ssize_t n;
        printf("hello: /etc/motd.txt via VFS:\n");
        while ((n = read(fd, buf, sizeof(buf))) > 0)
        {
            write(STDOUT_FILENO, buf, (size_t)n);
        }
        close(fd);
    }

    /* Phase 3: dynamic memory via mmap + malloc (works: grant items are
     * delivered; see the header comment). */
    printf("hello: requesting memory from root (ROOT_ALLOC_MEM grant)...\n");
    fflush(stdout);
    char *const dynamic = malloc(64);
    if (dynamic == NULL)
    {
        printf("hello: malloc failed, errno=%d\n", errno);
    }
    else
    {
        snprintf(dynamic, 64, "hello: malloc'd buffer says hi (%d)", 42);
        printf("%s\n", dynamic);
        free(dynamic);
        printf("hello: freed the buffer\n");
    }

    /* Phase 4: standard C FILE API. fopen() allocates a FILE structure
     * (newlib sfmoreglue -> _malloc_r), which works now that grant items
     * are delivered (see the header comment). */
    FILE *const version = fopen("/etc/version", "r");
    if (version == NULL)
    {
        printf("hello: fopen /etc/version failed, errno=%d\n", errno);
    }
    else
    {
        char line[128];
        while (fgets(line, sizeof(line), version) != NULL)
        {
            printf("hello: /etc/version: %s", line);
        }
        fclose(version);
    }

    printf("hello: done\n");
    return 0;
}
