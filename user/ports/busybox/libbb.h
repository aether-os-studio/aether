#pragma once
#include <byteswap.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <libgen.h>
#include <limits.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

#define ALIGN1
#define ALIGN2
#define ALIGN4
#define ALIGN_PTR
#define FIX_ALIASING
#define MAIN_EXTERNALLY_VISIBLE
#define FAST_FUNC
#define NOINLINE __attribute__((noinline))
#define UNUSED_PARAM __attribute__((unused))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BUILD_BUG_ON(x) _Static_assert(!(x), #x)
#define ENABLE_FEATURE_FANCY_ECHO 1
#define ENABLE_FEATURE_WC_LARGE 1
#define ENABLE_FEATURE_DD_IBS_OBS 1
#define ENABLE_FEATURE_DD_STATUS 1
#define ENABLE_FEATURE_DD_THIRD_STATUS_LINE 0
#define ENABLE_FEATURE_DD_SIGNAL_HANDLING 0
#define IF_FEATURE_DD_IBS_OBS(...) __VA_ARGS__
#define IF_FEATURE_DD_STATUS(...) __VA_ARGS__
#define ENABLE_LFS 1
#define ENABLE_EGREP 0
#define ENABLE_FGREP 0
#define ENABLE_EXTRA_COMPAT 0
#define IF_EXTRA_COMPAT(...)
#define ENABLE_FEATURE_GREP_CONTEXT 1
#define IF_FEATURE_GREP_CONTEXT(...) __VA_ARGS__
#define Optional_argument "\1"
#define ENABLE_FEATURE_CLEAN_UP 1
#define ENABLE_DESKTOP 1
#define ENABLE_UNAME 1
#define ENABLE_BB_ARCH 0
#define ENABLE_ASH_SLEEP 0
#define CONFIG_UNAME_OSNAME "Aether"
#define ENABLE_FEATURE_LS_FILETYPES 1
#define ENABLE_FEATURE_LS_FOLLOWLINKS 1
#define ENABLE_FEATURE_LS_RECURSIVE 1
#define ENABLE_FEATURE_LS_SORTFILES 1
#define ENABLE_FEATURE_LS_TIMESTAMPS 0
#define ENABLE_FEATURE_LS_WIDTH 0
#define ENABLE_FEATURE_LS_COLOR 0
#define ENABLE_FEATURE_LS_USERNAME 0
#define ENABLE_LONG_OPTS 0
#define ENABLE_FEATURE_HUMAN_READABLE 0
#define ENABLE_SELINUX 0
#define ENABLE_FEATURE_VERBOSE 1
#define IF_FEATURE_VERBOSE(...) __VA_ARGS__
#define IF_FEATURE_LS_FILETYPES(...) __VA_ARGS__
#define IF_FEATURE_LS_FOLLOWLINKS(...) __VA_ARGS__
#define IF_FEATURE_LS_RECURSIVE(...) __VA_ARGS__
#define IF_FEATURE_LS_SORTFILES(...) __VA_ARGS__
#define IF_FEATURE_LS_TIMESTAMPS(...)
#define IF_NOT_FEATURE_LS_TIMESTAMPS(...) __VA_ARGS__
#define IF_FEATURE_LS_WIDTH(...)
#define IF_FEATURE_LS_COLOR(...)
#define IF_FEATURE_HUMAN_READABLE(...)
#define IF_SELINUX(...)
#define IF_LONG_OPTS(...)
#define IF_LS(...) __VA_ARGS__
#define IF_UNAME(...) __VA_ARGS__
#define IF_FEATURE_CATV(...)
#define IF_FEATURE_CATN(...)
#define IF_INCLUDE_SUSv2(...)
#define IF_NOT_INCLUDE_SUSv2(...) __VA_ARGS__
#define FILEUTILS_RECUR 1
#define FILEUTILS_FORCE 2
#define FILEUTILS_INTERACTIVE 4
#define FILEUTILS_VERBOSE 8
#define FILEUTILS_IGNORE_CHMOD_ERR 16
#define DOT_OR_DOTDOT(s) (!strcmp(s, ".") || !strcmp(s, ".."))
#define NOT_LONE_CHAR(s, c) ((s)[0] != (c) || (s)[1])
#define HUMAN_READABLE_MAX_WIDTH_STR "7"
#define ENABLE_LOCALE_SUPPORT 0
#define ENABLE_FTPD 0
typedef uint64_t uoff_t;
DIR *warn_opendir(const char *);
char *make_human_readable_str(off_t, unsigned long, unsigned long);
#define overlapping_strcpy(d, s) memmove(d, s, strlen(s) + 1)
#define LONE_CHAR(s, c) (!NOT_LONE_CHAR(s, c))
#if __SIZEOF_LONG__ == 8
#define OFF_FMT "l"
#else
#define OFF_FMT "ll"
#endif
#define GETOPT_RESET() (optind = 0)
#define getopt32long(argv, opts, longs, ...) getopt32(argv, opts, ##__VA_ARGS__)
#define CONFIG_FEATURE_COPYBUF_KB 4
#define ENABLE_FEATURE_USE_SENDFILE 0
#define bb_msg_standard_input "-"
#define bb_msg_standard_output "-"
#define bb_msg_invalid_arg_to "invalid argument '%s' to '%s'"
#define LONE_DASH(s) LONE_CHAR(s, '-')
#define exit_SUCCESS() exit(EXIT_SUCCESS)
#define bb_simple_perror_msg_and_die(s)                                        \
    do {                                                                       \
        bb_perror_msg("%s", s);                                                \
        xfunc_die();                                                           \
    } while (0)
#define bb_msg_read_error "read"
#define bb_simple_error_msg_and_die(s) bb_error_msg_and_die("%s", s)
#define xfunc_die() exit(xfunc_error_retval)
ssize_t safe_read(int, void *, size_t);
#define bb_msg_write_error "write"
#define bb_putchar putchar
#define fputs_stdout(s) fputs(s, stdout)
#define fflush_all() fflush(NULL)
#define fflush_stdout_and_exit(code) exit((code) || ferror(stdout))
#define fflush_stdout_and_exit_SUCCESS() fflush_stdout_and_exit(EXIT_SUCCESS)
#define bb_simple_perror_msg perror
#define bb_simple_error_msg(s) bb_error_msg("%s", s)
#define xuid2uname(id) (getpwuid(id)->pw_name)
#define xmalloc_ttyname(fd) ttyname(fd)
#define xrealloc_getcwd_or_warn(p) getcwd(p, 0)
#define bkm_suffixes NULL
#define major(d) ((unsigned)((d) >> 8))
#define minor(d) ((unsigned)((d) & 255))

typedef unsigned char smallint;
typedef unsigned char smalluint;
typedef int exitcode_t;
typedef unsigned duration_t;
typedef struct llist {
    struct llist *link;
    char *data;
} llist_t;
extern const char *applet_name;
extern const char *const bb_argv_dash[];
extern uint32_t option_mask32;
extern int xfunc_error_retval;
uint32_t getopt32(char **, const char *, ...);
_Noreturn void bb_show_usage(void);
_Noreturn void bb_error_msg_and_die(const char *, ...);
_Noreturn void bb_perror_nomsg_and_die(void);
void bb_perror_msg(const char *, ...);
void bb_error_msg(const char *, ...);
void die_if_ferror_stdout(void);
void bb_warn_ignoring_args(char *);
void *xmalloc(size_t);
void *xzalloc(size_t);
char *xasprintf(const char *, ...);
char *xmalloc_readlink_or_warn(const char *);
char *last_char_is(const char *, int);

void llist_add_to_end(llist_t **, void *);
void llist_add_to(llist_t **, void *);
void llist_free(llist_t *, void (*)(void *));
unsigned xatoi_positive(const char *);
unsigned xatou(const char *);
unsigned long xatoul_sfx(const char *, void *);
struct suffix_mult {
    const char *suffix;
    unsigned multiplier;
};
extern const struct suffix_mult cwbkMG_suffixes[];
unsigned long long xatoull_sfx(const char *, const struct suffix_mult *);
unsigned long xatoul_range_sfx(const char *, unsigned long, unsigned long,
                               const struct suffix_mult *);
unsigned string_array_len(char **);
char *bb_mode_string(char *, mode_t);
char *concat_path_file(const char *, const char *);
char *concat_subpath_file(const char *, const char *);
int bb_ask_y_confirmation(void);
int bb_make_directory(char *, long, int);
int bb_parse_mode(const char *, unsigned);
int remove_file(const char *, int);
int open_or_warn_stdin(const char *);
FILE *fopen_or_warn_stdin(const char *);
FILE *xfopen_stdin(const char *);
#define fopen_for_read(path) fopen(path, "r")
char *xmalloc_fgetline(FILE *);
int fclose_if_not_stdin(FILE *);
off_t bb_copyfd_eof(int, int);
int bb_cat(char **);
const char *bb_basename(const char *);
char *bb_get_last_path_component_strip(char *);
char *single_argv(char **);
char **skip_dash_dash(char **);
char bb_process_escape_sequence(const char **);
ssize_t safe_write(int, const void *, size_t);
ssize_t full_write(int, const void *, size_t);
ssize_t full_read(int, void *, size_t);
int xopen(const char *, int);
void xmove_fd(int, int);
off_t xlseek(int, off_t, int);
int index_in_strings(const char *, const char *);
char *strcasestr(const char *, const char *);

enum {
    ACTION_RECURSE = 1,
    ACTION_FOLLOWLINKS = 2,
    ACTION_FOLLOWLINKS_L0 = 4,
    ACTION_DEPTHFIRST = 8,
    ACTION_QUIET = 16,
    ACTION_DANGLING_OK = 32,
    FALSE = 0,
    TRUE = 1,
    SKIP = 2
};
struct recursive_state;
typedef int (*recursive_action_fn)(struct recursive_state *, const char *,
                                   struct stat *);
typedef struct recursive_state {
    unsigned flags, depth;
    void *userData;
    recursive_action_fn fileAction, dirAction;
} recursive_state_t;
int recursive_action(const char *, unsigned, recursive_action_fn,
                     recursive_action_fn, void *);
static inline ssize_t full_write1_str(const char *text) {
    return full_write(STDOUT_FILENO, text, strlen(text));
}
