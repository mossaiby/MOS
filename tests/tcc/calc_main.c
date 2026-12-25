#include <stdio.h>
#include "calc.h"

int main(int argc, char** argv) {
    const char* expr = argc > 1 ? argv[1] : "3 4 + 2.5 *";
    printf("calc: %s = %.2f (%d ops)\n", expr, eval_rpn(expr), calc_ops);
    return 0;
}
