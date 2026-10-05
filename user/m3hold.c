#include "tweak.h"
void main(void) {
    if (tweak_sleep(1)) tweak_exit(1);
    tweak_exit(0);
}
