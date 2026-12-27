#!/bin/tcc -run
/* A C script (tests/tcc): the kernel runs it through its #! line, tcc -run compiles and runs it. */
#include <stdio.h>

int main(int argc, char** argv) {
    printf("script:");
    for (int i = 0; i < argc; i++) printf(" %s", argv[i]);
    printf("\n");
    return 7;
}
