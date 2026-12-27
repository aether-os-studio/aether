#pragma once
extern int optind, opterr, optopt, optreset;
extern char *optarg;
int getopt(int, char *const *, const char *);
