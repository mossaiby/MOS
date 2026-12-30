#ifndef _GETOPT_H
#define _GETOPT_H
/* Command-line options: POSIX getopt and the GNU getopt_long / getopt_long_only. Options are
   taken until the first operand or "--" (as POSIXLY_CORRECT; operands are not permuted). */
#ifdef __cplusplus
extern "C" {
#endif
extern char* optarg;
extern int optind, opterr, optopt;
int getopt(int argc, char* const argv[], const char* optstring);

struct option {
    const char* name;
    int has_arg;        /* no_argument, required_argument or optional_argument */
    int* flag;          /* null: getopt_long returns val; else *flag = val and it returns 0 */
    int val;
};
#define no_argument       0
#define required_argument 1
#define optional_argument 2
int getopt_long(int argc, char* const argv[], const char* optstring, const struct option* longopts,
                int* longindex);
int getopt_long_only(int argc, char* const argv[], const char* optstring,
                     const struct option* longopts, int* longindex);
#ifdef __cplusplus
}
#endif
#endif
