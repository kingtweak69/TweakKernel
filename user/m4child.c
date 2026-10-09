#include "m4lib.h"

/* Section consumer: maps a section duplicated into this process. */
void main(void) {
    long inbox = m4_find(TWEAK_HANDLE_PORT, 8 /* RECV */);
    long ids[2];
    CHECK(tweak_recv(inbox, (char *)ids, sizeof(ids)) == sizeof(ids));
    long rw = ids[0], ro = ids[1];
    CHECK((tweak_handle_info(rw) >> 32) == TWEAK_HANDLE_SECTION);
    CHECK((tweak_handle_info(rw) & 0xFFFFFFFF) == (TWEAK_RIGHT_READ | TWEAK_RIGHT_WRITE));
    CHECK((tweak_handle_info(ro) & 0xFFFFFFFF) == TWEAK_RIGHT_READ);
    CHECK(tweak_section_map(rw, 0, RX, 0, 0) == -TWEAK_ERR_PERM);
    CHECK(tweak_section_map(ro, 0, RW, 0, 0) == -TWEAK_ERR_PERM);
    long view = tweak_section_map(rw, 0, RW, 0, 0);
    CHECK(view > 0);
    volatile unsigned long *a = (volatile unsigned long *)view;
    CHECK(a[0] == 0xC0DE0000UL && a[512] == 0xFEED);
    a[1] = 0xAB1E;
    long peek = tweak_section_map(ro, 0, RO, 4096, 0);
    CHECK(peek > 0 && ((volatile unsigned long *)peek)[0] == 0xFEED);
    /* Exit with both views still mapped: teardown must unmap, not free. */
    tweak_exit(0);
}
