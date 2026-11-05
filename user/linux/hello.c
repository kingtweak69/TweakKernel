#include <unistd.h>

int main(void) {
    static const char msg[] = "LINUX_HELLO_OK\n";
    if (write(1, msg, sizeof msg - 1) != (ssize_t)(sizeof msg - 1)) {
        return 1;
    }
    return 0;
}
