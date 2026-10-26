#pragma once

#include "tweak/io.h"
#include "tweak/syscall.h"
#include "tweak/vm.h"

/* PE image objects (M7). IMAGE_CREATE parses a file's PE32+ headers,
 * validates them (include/tweak/pe.h), and lays the image out once into a
 * section's frames. Mapping (vm_map_image) copies and relocates per process;
 * process creation maps an executable plus an optional loader image. */

/* Returns a new image section owning one reference, or 0 with *err set:
 * NOTSUP for 32-bit or non-x86-64 images, INVAL for malformed or
 * policy-violating ones, NOMEM, or IO for a device error. */
Section *image_create(KFile *f, int *err);
void image_info(const Section *s, TweakImageInfo *out);
