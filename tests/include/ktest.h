#ifndef KTEST_H
#define KTEST_H

#include <kernel/base.h>

enum ktest_status { KTEST_PENDING, KTEST_PASS, KTEST_FAIL };

struct ktest_case {
    const char *name;
    bool (*prepare)(void);
    bool (*run)(void);
    void (*release)(void);
    void (*start)(void);
    enum ktest_status (*poll)(void);
    bool parallel;
};

extern const struct ktest_case ktest_cases[];
extern const size_t ktest_case_count;

void ktest_run(void);
void ktest_cpu(void);
void ktest_poll(void);
bool ktest_check_at(bool condition, const char *expression, const char *file,
                    unsigned int line);
NORETURN void ktest_abort(void);

#define KTEST_CHECK(condition)                                                 \
    ktest_check_at((condition), #condition, __FILE__, __LINE__)

#endif
