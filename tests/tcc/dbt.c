/* A program for the db test in the shell session (tcc -g on MOS). */
#include <stdio.h>

int counter = 7;

int square(int x) {
    int r = x * x;
    return r;
}

int main(int argc, char** argv) {
    int total = 0;
    const char* name = "debug me";
    for (int i = 1; i <= 3; i++)
        total += square(i);
    counter += total;
    printf("total=%d counter=%d %s\n", total, counter, name);
    return total;
}
