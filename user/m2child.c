#include "tweak.h"

static void write_str(const char *text) {
    unsigned long len = 0;
    while (text[len] != 0) {
        len++;
    }
    tweak_write(text, len);
}

void main(void) {
    long port = tweak_inherit();
    if (port <= 0) {
        tweak_exit(1);
    }
    char scratch[4];
    long denied = tweak_recv(port, scratch, 4);
    if (denied != -TWEAK_ERR_PERM) {
        tweak_exit(1);
    }
    write_str("child: perm\n");
    if (tweak_handle(0) >= 0) {
        tweak_exit(1);
    }
    char msg[4];
    msg[0] = 'p';
    msg[1] = 'i';
    msg[2] = 'n';
    msg[3] = 'g';
    if (tweak_send(port, msg, 4) != 4) {
        tweak_exit(1);
    }
    tweak_exit(42);
}
