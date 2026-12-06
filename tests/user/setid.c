/* What a program turned out to be, said by the program itself. */

#include <stdint.h>
#include <sys/auxv.h>
#include <unistd.h>

/* The order the parent reads them in, which is the order POSIX names them:
 * real, effective and saved, for the user and then the group. */
struct report {
    uint32_t uid;
    uint32_t euid;
    uint32_t suid;
    uint32_t gid;
    uint32_t egid;
    uint32_t sgid;
};

int main(void) {
    struct report report;
    if (getresuid(&report.uid, &report.euid, &report.suid) != 0 ||
        getresgid(&report.gid, &report.egid, &report.sgid) != 0)
        return 1;
    if (getauxval(AT_UID) != report.uid || getauxval(AT_EUID) != report.euid ||
        getauxval(AT_GID) != report.gid || getauxval(AT_EGID) != report.egid ||
        getauxval(AT_SECURE) != (unsigned long)(report.uid != report.euid ||
                                                report.gid != report.egid))
        return 2;
    ssize_t written = write(1, &report, sizeof(report));
    if (written != (ssize_t)sizeof(report))
        return 3;
    return 0;
}
