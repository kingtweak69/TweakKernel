#include "tweak.h"
void main(void) {
    long port = tweak_inherit();
    char bytes[64];
    for (int i = 0; i < 64; i++) bytes[i] = (char)i;
    if (port <= 0 || tweak_sleep(1) != 0 || tweak_send(port, bytes, 64) != 64) tweak_exit(1);
    if (tweak_close(port) != 0 || tweak_inherit() != 0 || tweak_close(port) != -TWEAK_ERR_BADH) tweak_exit(2);
    tweak_exit(43);
}
