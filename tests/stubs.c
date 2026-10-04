#include "tweak/panic.h"

#include <stdio.h>
#include <stdlib.h>

void panic_at(const char *file, int line, const char *msg) {
    fprintf(stderr, "host panic at %s:%d: %s\n", file ? file : "?", line, msg ? msg : "");
    abort();
}
