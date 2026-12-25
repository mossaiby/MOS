/* tcc on MOS: a program in several files (calc_main.c, calc.c). */
#ifndef CALC_H
#define CALC_H

struct stack {
    double v[32];
    int n;
};

void push(struct stack* s, double x);
double pop(struct stack* s);
double eval_rpn(const char* expr);   /* "3 4 + 2 *" */
extern int calc_ops;                 /* operators applied so far */

#endif
