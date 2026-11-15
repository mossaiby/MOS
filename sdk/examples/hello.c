/* Console output: the classic first program. */
#include <stdio.h>
#include <mos/mos.h>

int main(int argc, char** argv) {
    mos_utsname u;
    mos_uname(&u);
    printf("Hello from C on %s %s!\n", u.sysname, u.release);
    for (int i = 1; i < argc; i++) printf("  argv[%d] = %s\n", i, argv[i]);
    return 0;
}
