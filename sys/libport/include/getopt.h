#pragma once
extern int optind, opterr, optopt, optreset;
extern char *optarg;
int getopt(int, char *const *, const char *);
enum { no_argument, required_argument, optional_argument };
struct option {
    const char *name;
    int has_arg;
    int *flag;
    int val;
};
int getopt_long(int, char *const *, const char *, const struct option *, int *);
