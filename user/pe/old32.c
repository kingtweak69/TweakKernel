/* old32.exe: a genuine 32-bit (PE32, i386) Windows executable. TweakKernel
 * runs only x86-64 code, so IMAGE_CREATE must refuse it with NOTSUP. */
void mainCRTStartup(void) {
    for (;;) {
    }
}
