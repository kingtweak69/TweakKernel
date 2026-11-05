#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static void die(const char *m) {
    size_t n = 0;
    while (m[n]) {
        n++;
    }
    (void)write(2, m, n);
    (void)write(2, "\n", 1);
    _exit(1);
}

int main(void) {
    struct utsname u;
    if (uname(&u) != 0 || strcmp(u.sysname, "Linux") != 0 || strcmp(u.machine, "x86_64") != 0) {
        die("uname");
    }
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000L) {
        die("clock");
    }
    void *p = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        die("mmap");
    }
    memset(p, 0x5a, 8192);
    if (((unsigned char *)p)[100] != 0x5a || munmap(p, 8192) != 0) {
        die("munmap");
    }
    int fd = open("/TweakOS/System/linux-msg.txt", O_RDONLY);
    if (fd < 0) {
        die("open");
    }
    char buf[32];
    ssize_t n = read(fd, buf, sizeof buf);
    if (n < 12 || memcmp(buf, "LINUX_CAT_OK", 12) != 0) {
        die("read");
    }
    close(fd);
    static const char ok[] = "LINUX_BASICS_OK\n";
    if (write(1, ok, sizeof ok - 1) != (ssize_t)(sizeof ok - 1)) {
        return 1;
    }
    return 0;
}
