#include <stdlib.h>
#include <ctype.h>
#include "calc.h"

int calc_ops;

void push(struct stack* s, double x) { if (s->n < 32) s->v[s->n++] = x; }
double pop(struct stack* s) { return s->n > 0 ? s->v[--s->n] : 0; }

double eval_rpn(const char* p) {
    struct stack s = {{0}, 0};
    while (*p) {
        if (isspace((unsigned char)*p)) { p++; continue; }
        if (isdigit((unsigned char)*p) || (*p == '.' && isdigit((unsigned char)p[1]))) {
            char* end;
            push(&s, strtod(p, &end));
            p = end;
            continue;
        }
        double b = pop(&s), a = pop(&s);
        switch (*p++) {
        case '+': push(&s, a + b); break;
        case '-': push(&s, a - b); break;
        case '*': push(&s, a * b); break;
        case '/': push(&s, a / b); break;
        default: return 0;
        }
        calc_ops++;
    }
    return pop(&s);
}
