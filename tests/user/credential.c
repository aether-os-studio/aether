/* Who a process is, and what it may become. */

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* The two identities this program moves between. */
#define OTHER_USER 1000U
#define STRANGER_USER 2000U
#define OTHER_GROUP 100U
#define STRANGER_GROUP 200U
#define EXTRA_GROUP 5U

static int failures;

/* What a program said it was, in the order POSIX names the numbers: real,
 * effective and saved, for the user and then for the group. */
struct identity_report {
    uint32_t uid;
    uint32_t euid;
    uint32_t suid;
    uint32_t gid;
    uint32_t egid;
    uint32_t sgid;
};

/* Every step says what it expected and what it got, and a step that fails does
 * not stop the run: what a reader wants from a failed check is the shape of the
 * whole thing, and a program that stopped at the first surprise would say only
 * that something went wrong. */
static void require(bool held, const char *what) {
    if (held)
        return;
    int seen = errno;
    printf("credential: %s (errno %d: %s)\n", what, seen, strerror(seen));
    ++failures;
}

/* The three user identities as a triple, in the order POSIX names them. */
static void resuid(unsigned int *real, unsigned int *effective,
                   unsigned int *saved) {
    if (getresuid(real, effective, saved) != 0) {
        printf("credential: getresuid: %s\n", strerror(errno));
        *real = *effective = *saved = (unsigned int)-1;
    }
}

static void resgid(unsigned int *real, unsigned int *effective,
                   unsigned int *saved) {
    if (getresgid(real, effective, saved) != 0) {
        printf("credential: getresgid: %s\n", strerror(errno));
        *real = *effective = *saved = (unsigned int)-1;
    }
}

/* Whether a call failed with exactly this errno, which is the only thing that
 * tells a refusal apart from a call that worked or one that was not
 * implemented. */
static bool refused_with(int result, int expected, int *seen) {
    *seen = result == 0 ? 0 : errno;
    return result != 0 && errno == expected;
}

/* The identity every program below is run as, which is neither the one the
 * check has nor the one any of the files carries: what is being asked is what a
 * file does to a process that is not its owner, and a process that were the
 * owner would be told nothing by a file that says "become the owner". */
#define RUNNER_USER 1000U

/* Run `path` as a program and read back what it turned out to be. */
static bool run_program(const char *path, struct identity_report *seen) {
    int fds[2];
    if (pipe(fds) != 0) {
        printf("credential: pipe: %s\n", strerror(errno));
        return false;
    }
    pid_t child = fork();
    if (child < 0) {
        printf("credential: fork: %s\n", strerror(errno));
        (void)close(fds[0]);
        (void)close(fds[1]);
        return false;
    }
    if (child == 0) {
        /* The group goes first, because a process that has given up the right
         * to choose its user can no longer choose its group either. */
        (void)close(fds[0]);
        if (dup2(fds[1], 1) != 1)
            _exit(120);
        (void)close(fds[1]);
        if (setresgid(RUNNER_USER, RUNNER_USER, RUNNER_USER) != 0 ||
            setresuid(RUNNER_USER, RUNNER_USER, RUNNER_USER) != 0)
            _exit(121);
        execl(path, path, (char *)NULL);
        _exit(122);
    }
    (void)close(fds[1]);
    memset(seen, 0, sizeof(*seen));
    size_t done = 0;
    while (done < sizeof(*seen)) {
        ssize_t got =
            read(fds[0], (uint8_t *)seen + done, sizeof(*seen) - done);
        if (got <= 0)
            break;
        done += (size_t)got;
    }
    (void)close(fds[0]);
    int status = 0;
    if (waitpid(child, &status, 0) < 0) {
        printf("credential: waitpid: %s\n", strerror(errno));
        return false;
    }
    if (done != sizeof(*seen) || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0) {
        printf("credential: %s did not report (read %zu of %zu, status %d)\n",
               path, done, sizeof(*seen), status);
        return false;
    }
    return true;
}

/* Whether a program came back as exactly this, which is what most of the cases
 * below are. */
static bool became(const struct identity_report *seen, uint32_t uid,
                   uint32_t euid, uint32_t suid, uint32_t gid, uint32_t egid,
                   uint32_t sgid) {
    return seen->uid == uid && seen->euid == euid && seen->suid == suid &&
           seen->gid == gid && seen->egid == egid && seen->sgid == sgid;
}

static void report_identity(const char *what, const char *path,
                            const struct identity_report *seen) {
    printf("credential: %s (%s reported %u/%u/%u %u/%u/%u)\n", what, path,
           seen->uid, seen->euid, seen->suid, seen->gid, seen->egid,
           seen->sgid);
    ++failures;
}

int main(void) {
    /* Section one: the machine's own programs are the root, and the root has no
     * groups beyond itself. */
    unsigned int real, effective, saved;
    resuid(&real, &effective, &saved);
    require(getuid() == 0 && geteuid() == 0 && getgid() == 0 && getegid() == 0,
            "a session did not start as the root");
    require(real == 0 && effective == 0 && saved == 0,
            "the three identities of a new process are not all the root");
    require(getgroups(0, NULL) == 0, "a new process has supplementary groups");

    /* Section two: what a `-1` means in the three-argument calls. */
    require(setresuid((uid_t)-1, (uid_t)-1, (uid_t)-1) == 0 &&
                setresgid((gid_t)-1, (gid_t)-1, (gid_t)-1) == 0,
            "a call that named nothing to change was refused");
    resuid(&real, &effective, &saved);
    require(real == 0 && effective == 0 && saved == 0,
            "a call that named nothing to change changed something");

    /* The one-identity calls answer `-1` the other way round, and the two
     * answers are the point of them being different calls. */
    int ignored = 0;
    require(refused_with(setuid((uid_t)-1), EINVAL, &ignored),
            "setuid of an identity that does not exist was not refused");
    require(refused_with(setgid((gid_t)-1), EINVAL, &ignored),
            "setgid of an identity that does not exist was not refused");
    require(seteuid((uid_t)-1) == 0 && setegid((gid_t)-1) == 0,
            "a call to act as the identity already held was refused");
    resuid(&real, &effective, &saved);
    require(real == 0 && effective == 0 && saved == 0,
            "a call to act as the identity already held changed something");

    /* Each of the three is named on its own and the whole triple is read back
     * after it, so what is being checked is which of the three moved. */
    require(setresuid(OTHER_USER, (uid_t)-1, (uid_t)-1) == 0,
            "the root could not set the real identity alone");
    resuid(&real, &effective, &saved);
    require(real == OTHER_USER && effective == 0 && saved == 0,
            "naming the real identity changed one of the others");
    require(setresuid(0, 0, 0) == 0,
            "the root could not put its identity back");

    require(setresuid((uid_t)-1, OTHER_USER, (uid_t)-1) == 0,
            "the root could not set the effective identity alone");
    resuid(&real, &effective, &saved);
    require(real == 0 && effective == OTHER_USER && saved == 0,
            "naming the effective identity changed one of the others");
    require(setresuid(0, 0, 0) == 0,
            "the root could not put its identity back");

    require(setresuid((uid_t)-1, (uid_t)-1, OTHER_USER) == 0,
            "the root could not set the saved identity alone");
    resuid(&real, &effective, &saved);
    require(real == 0 && effective == 0 && saved == OTHER_USER,
            "naming the saved identity changed one of the others");
    require(setresuid(0, 0, 0) == 0,
            "the root could not put its identity back");

    /* The same three, one at a time, for the group. */
    require(setresgid(OTHER_GROUP, (gid_t)-1, (gid_t)-1) == 0,
            "the root could not set the real group alone");
    resgid(&real, &effective, &saved);
    require(real == OTHER_GROUP && effective == 0 && saved == 0,
            "naming the real group changed one of the others");
    require(setresgid(0, 0, 0) == 0, "the root could not put its group back");

    require(setresgid((gid_t)-1, OTHER_GROUP, (gid_t)-1) == 0,
            "the root could not set the effective group alone");
    resgid(&real, &effective, &saved);
    require(real == 0 && effective == OTHER_GROUP && saved == 0,
            "naming the effective group changed one of the others");
    require(setresgid(0, 0, 0) == 0, "the root could not put its group back");

    require(setresgid((gid_t)-1, (gid_t)-1, OTHER_GROUP) == 0,
            "the root could not set the saved group alone");
    resgid(&real, &effective, &saved);
    require(real == 0 && effective == 0 && saved == OTHER_GROUP,
            "naming the saved group changed one of the others");
    require(setresgid(0, 0, 0) == 0, "the root could not put its group back");

    /* Section three: what the root may do, and what the saved identity is for.
     */
    gid_t groups[4] = {EXTRA_GROUP, 0, 0, 0};
    require(setgroups(1, groups) == 0, "the root could not set its groups");
    require(getgroups(0, NULL) == 1,
            "the group count did not follow the group that was set");
    int listed = getgroups(4, groups);
    if (listed != 1 || groups[0] != EXTRA_GROUP) {
        printf("credential: getgroups answered %d with %u in the list, and %u "
               "was set\n",
               listed, (unsigned)groups[0], (unsigned)EXTRA_GROUP);
        ++failures;
    }

    require(setresgid((gid_t)-1, OTHER_GROUP, (gid_t)-1) == 0,
            "the root could not become another group by the saved-set call");
    resgid(&real, &effective, &saved);
    require(real == 0 && effective == OTHER_GROUP && saved == 0,
            "becoming a group changed an identity the call did not name");

    require(setresuid((uid_t)-1, OTHER_USER, (uid_t)-1) == 0,
            "the root could not become another user by the saved-set call");
    resuid(&real, &effective, &saved);
    require(real == 0 && effective == OTHER_USER && saved == 0,
            "becoming a user changed an identity the call did not name");

    /* What the identity is *for* beyond becoming: a file a process makes while
     * acting as a user is the user's. */
    mode_t previous = umask(0022);
    int made = open("/tmp/credential-made", O_CREAT | O_EXCL | O_WRONLY, 0666);
    if (made < 0) {
        printf("credential: a file could not be made: %s\n", strerror(errno));
        ++failures;
    } else {
        struct stat info;
        if (fstat(made, &info) != 0) {
            printf("credential: fstat: %s\n", strerror(errno));
            ++failures;
        } else {
            require((info.st_mode & 07777) == 0644,
                    "a file was not made with the mode it was asked for");
            require(info.st_uid == OTHER_USER,
                    "a file was not made to belong to the identity that made "
                    "it");
            require(info.st_gid == OTHER_GROUP,
                    "a file was not made in the group of the identity that "
                    "made it");
        }
        require(close(made) == 0, "a file could not be closed");
        require(unlink("/tmp/credential-made") == 0,
                "a file could not be removed");
    }
    (void)umask(previous);

    /* Section four: what a process that is not the root may not do. */
    int seen = 0;
    require(refused_with(setuid(STRANGER_USER), EPERM, &seen),
            "a user could become a stranger");
    require(refused_with(setresuid((uid_t)-1, (uid_t)-1, STRANGER_USER), EPERM,
                         &seen),
            "a user could name a stranger as its saved identity");
    require(refused_with(setgroups(0, NULL), EPERM, &seen),
            "a user could drop the groups of a process it does not own");
    resuid(&real, &effective, &saved);
    require(real == 0 && effective == OTHER_USER && saved == 0,
            "a refused call changed the identity anyway");

    /* Section five: the way back, which is what the saved identity is. */
    require(seteuid(0) == 0, "the saved identity could not be taken back");
    resuid(&real, &effective, &saved);
    require(real == 0 && effective == 0 && saved == 0,
            "taking the identity back did not restore it");

    /* Section six: what the identity decides about everything else. */
    struct stat info;
    require(setresgid(0, 0, 0) == 0, "the root could not put its group back");
    /* The mask is taken out of the way for the whole of this section, and that
     * is a correction the section before it earned: a mode a program asks for
     * is not the mode a file gets, and a check about *permissions* whose
     * directories were quietly given other ones would be asking about the mask
     * twice by accident. */
    mode_t previous_mask = umask(0);
    require(mkdir("/tmp/credential-private", 0700) == 0,
            "the root could not make a directory");
    int secret = open("/tmp/credential-private/secret",
                      O_CREAT | O_EXCL | O_WRONLY, 0600);
    require(secret >= 0, "the root could not make a file");
    if (secret >= 0)
        require(close(secret) == 0, "a file could not be closed");

    /* The directory is 0700 and belongs to the root, so a user may not go
     * through it -- and that single bit is what makes everything inside it
     * unreachable, whatever the modes of the things inside say. */
    require(setresuid((uid_t)-1, OTHER_USER, (uid_t)-1) == 0,
            "the root could not become another user");
    require(refused_with(stat("/tmp/credential-private/secret", &info), EACCES,
                         &seen),
            "a directory with no search bit was walked through");
    require(refused_with(open("/tmp/credential-private/secret", O_RDONLY),
                         EACCES, &seen),
            "a file was reached through a directory with no search bit");
    require(refused_with(mkdir("/tmp/credential-private/inside", 0755), EACCES,
                         &seen),
            "a name was made in a directory that may not be searched");

    /* A directory anyone may write and nobody may search: the same two
     * questions with the opposite answers, which is what tells the two bits
     * apart. */
    require(seteuid(0) == 0, "the root could not come back");
    require(mkdir("/tmp/credential-open", 0777) == 0,
            "the root could not make a directory");
    int unreadable = open("/tmp/credential-open/unreadable",
                          O_CREAT | O_EXCL | O_WRONLY, 0000);
    require(unreadable >= 0, "the root could not make a file");
    if (unreadable >= 0)
        require(close(unreadable) == 0, "a file could not be closed");
    require(setresuid((uid_t)-1, OTHER_USER, (uid_t)-1) == 0,
            "the root could not become another user");
    require(refused_with(open("/tmp/credential-open/unreadable", O_RDONLY),
                         EACCES, &seen),
            "a file with no read bit was read by somebody else");
    /* Changing what a file is belongs to whoever owns it, and that is a
     * different refusal from the one the mode gives: this caller is turned away
     * whatever the mode says, because the mode is the thing it is trying to
     * change. */
    require(refused_with(chmod("/tmp/credential-open/unreadable", 0666), EPERM,
                         &seen),
            "a file was given a mode by somebody who does not own it");
    /* Changing an owner is not asked about here, and the reason is the one
     * thing this section deliberately does not cover: there is no such
     * operation. */
    /* But the name is the directory's and not the file's, so a file this caller
     * may not read is a file it may remove. */
    require(unlink("/tmp/credential-open/unreadable") == 0,
            "a name could not be removed from a directory that may be written");
    require(mkdir("/tmp/credential-open/made", 0755) == 0,
            "a name could not be made in a directory that may be written");

    /* And the root, asked the same questions, is let in -- by every one of
     * them, including the file with no bits set at all. */
    require(seteuid(0) == 0, "the root could not come back");
    int as_root = open("/tmp/credential-private/secret", O_RDONLY);
    require(as_root >= 0, "the root could not reach its own file");
    if (as_root >= 0)
        require(close(as_root) == 0, "a file could not be closed");
    int unreadable_root = open("/tmp/credential-open/made", O_RDONLY);
    require(unreadable_root >= 0, "the root could not open a directory");
    if (unreadable_root >= 0)
        require(close(unreadable_root) == 0, "a directory could not be closed");

    /* The sticky bit, which is the one rule about removing a name that is not
     * the directory's mode. */
    require(setresuid((uid_t)-1, OTHER_USER, (uid_t)-1) == 0,
            "the root could not become another user");
    int mine =
        open("/tmp/credential-sticky", O_CREAT | O_EXCL | O_WRONLY, 0600);
    require(mine >= 0, "a user could not make a name in the shared directory");
    if (mine >= 0)
        require(close(mine) == 0, "a file could not be closed");
    require(seteuid(0) == 0, "the root could not come back");
    require(setresuid((uid_t)-1, STRANGER_USER, (uid_t)-1) == 0,
            "the root could not become a third identity");
    require(refused_with(unlink("/tmp/credential-sticky"), EPERM, &seen),
            "a name was removed from a sticky directory by a stranger");
    require(
        refused_with(open("/tmp/credential-sticky", O_RDONLY), EACCES, &seen),
        "a stranger read a file that is not theirs");
    /* The stranger may still make and remove its own name there: the sticky bit
     * takes away the power over other people's names and not the use of the
     * directory. */
    int theirs = open("/tmp/credential-own", O_CREAT | O_EXCL | O_WRONLY, 0600);
    require(theirs >= 0, "a stranger could not make a name in the shared "
                         "directory");
    if (theirs >= 0)
        require(close(theirs) == 0, "a file could not be closed");
    require(unlink("/tmp/credential-own") == 0,
            "a stranger could not remove a name that is its own");
    require(seteuid(0) == 0, "the root could not come back");
    require(unlink("/tmp/credential-sticky") == 0,
            "the root could not remove a name in the shared directory");
    require(rmdir("/tmp/credential-open/made") == 0,
            "a directory could not be removed");

    /* Handing a file to somebody else, which is the last of the questions a
     * mode is not the answer to. */
    require(setresuid((uid_t)-1, OTHER_USER, (uid_t)-1) == 0,
            "the root could not become another user");
    int handed =
        open("/tmp/credential-owned", O_CREAT | O_EXCL | O_WRONLY, 0600);
    require(handed >= 0, "a user could not make a file of its own");
    if (handed >= 0) {
        require(close(handed) == 0, "a file could not be closed");
        /* A file this caller owns, given to somebody else. */
        require(refused_with(
                    chown("/tmp/credential-owned", STRANGER_USER, (gid_t)-1),
                    EPERM, &seen),
                "a file was given to another user by its owner");
        /* A group the process is not in. It owns the file and it still may
         * not, which is the half of the rule that is about the group. */
        require(refused_with(
                    chown("/tmp/credential-owned", (uid_t)-1, STRANGER_GROUP),
                    EPERM, &seen),
                "a file was put in a group its owner is not in");
        /* And a group it *is* in -- the supplementary one it was given in
         * section three -- which is the case the rule exists to allow. */
        require(chown("/tmp/credential-owned", (uid_t)-1, EXTRA_GROUP) == 0,
                "a file was not put in a group its owner is in");
        struct stat handed_info;
        require(stat("/tmp/credential-owned", &handed_info) == 0 &&
                    handed_info.st_gid == EXTRA_GROUP &&
                    handed_info.st_uid == OTHER_USER,
                "the ownership that was set is not the ownership the file "
                "has");
        /* `-1` on both is a call that names nothing to change, and the answer
         * to it is yes for the same reason it is for `setresuid`: a program
         * that asked to change nothing has not been refused anything. */
        require(chown("/tmp/credential-owned", (uid_t)-1, (gid_t)-1) == 0,
                "a call that named nothing to change was refused");
    }
    require(seteuid(0) == 0, "the root could not come back");
    /* And the root, which may do it: a file handed to a third identity is a
     * file it may still read back the numbers of. */
    require(chown("/tmp/credential-owned", STRANGER_USER, STRANGER_GROUP) == 0,
            "the root could not hand a file to another user");
    require(stat("/tmp/credential-owned", &info) == 0 &&
                info.st_uid == STRANGER_USER && info.st_gid == STRANGER_GROUP,
            "the root handed a file away and it did not change hands");
    require(unlink("/tmp/credential-owned") == 0,
            "a file could not be removed");
    (void)umask(previous_mask);

    /* Section seven: what a *file* decides. */
    struct identity_report ran;
    if (run_program("/tests/setid-owner", &ran)) {
        if (!became(&ran, RUNNER_USER, 0, 0, RUNNER_USER, RUNNER_USER,
                    RUNNER_USER))
            report_identity("running a setuid file did not make the process "
                            "its owner",
                            "/tests/setid-owner", &ran);
    } else {
        ++failures;
    }
    if (run_program("/tests/setid-plain", &ran)) {
        if (!became(&ran, RUNNER_USER, RUNNER_USER, RUNNER_USER, RUNNER_USER,
                    RUNNER_USER, RUNNER_USER))
            report_identity("running a file that asks for nothing changed "
                            "something",
                            "/tests/setid-plain", &ran);
    } else {
        ++failures;
    }
    /* The group bit, which is the half that is easy to leave out: the file
     * belongs to the root's group, and running it must change the effective and
     * saved group and leave the real one alone -- the same shape the user bit
     * has, one number over. */
    if (run_program("/tests/setid-group", &ran)) {
        if (!became(&ran, RUNNER_USER, RUNNER_USER, RUNNER_USER, RUNNER_USER, 0,
                    0))
            report_identity("running a setgid file did not make the process "
                            "its group",
                            "/tests/setid-group", &ran);
    } else {
        ++failures;
    }
    /* And a file with the group bit but no group execute, which is a shape that
     * means something else on the systems this borrows from. */
    if (run_program("/tests/setid-locked", &ran)) {
        if (!became(&ran, RUNNER_USER, RUNNER_USER, RUNNER_USER, RUNNER_USER,
                    RUNNER_USER, RUNNER_USER))
            report_identity("a group bit on a file that is not group "
                            "executable was honoured anyway",
                            "/tests/setid-locked", &ran);
    } else {
        ++failures;
    }
    /* None of that changed this process, and it is worth saying so: the switch
     * is the business of the program that ran the file, and a parent left
     * different by a child's exec would be a `fork` that could hand out an
     * identity backwards. */
    resuid(&real, &effective, &saved);
    require(real == 0 && effective == 0 && saved == 0,
            "running a file changed the identity of the process that ran it "
            "rather than of the program");

    /* Section eight: giving it up for good. */
    require(setresuid(OTHER_USER, OTHER_USER, OTHER_USER) == 0,
            "the root could not give up the root identity");
    resuid(&real, &effective, &saved);
    require(real == OTHER_USER && effective == OTHER_USER &&
                saved == OTHER_USER,
            "giving up the identity did not reach all three");
    require(refused_with(setuid(0), EPERM, &seen),
            "a user that gave up the root could become the root again");
    require(refused_with(setresuid((uid_t)-1, (uid_t)-1, 0), EPERM, &seen),
            "a user that gave up the root could name it as its saved identity");
    resuid(&real, &effective, &saved);
    require(real == OTHER_USER && effective == OTHER_USER &&
                saved == OTHER_USER,
            "a call that was refused changed the identity anyway");

    /* Section nine: what a child is. */
    pid_t child = fork();
    if (child < 0) {
        printf("credential: fork: %s\n", strerror(errno));
        ++failures;
    } else if (child == 0) {
        unsigned int child_real, child_effective, child_saved;
        resuid(&child_real, &child_effective, &child_saved);
        int status = 0;
        if (getuid() != OTHER_USER || geteuid() != OTHER_USER ||
            getgid() != 0 || child_real != OTHER_USER ||
            child_effective != OTHER_USER || child_saved != OTHER_USER)
            status = 1;
        /* The groups cross a fork as well, and they are the one part of the
         * identity that is a list: a child that inherited three of four would
         * be a child that could not read a file its parent could. */
        gid_t inherited[4] = {0, 0, 0, 0};
        if (getgroups(4, inherited) != 1 || inherited[0] != EXTRA_GROUP)
            status = 2;
        _exit(status);
    } else {
        int status = 0;
        if (waitpid(child, &status, 0) < 0) {
            printf("credential: waitpid: %s\n", strerror(errno));
            ++failures;
        } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            printf("credential: a child did not inherit the identity "
                   "(status %d)\n",
                   status);
            ++failures;
        }
    }

    if (failures != 0) {
        printf("credential: %d steps did not hold\n", failures);
        return 1;
    }
    /* Printed before the marker and not instead of it: the harness waits for
     * the line below, and this one is in the log for reading. */
    resuid(&real, &effective, &saved);
    printf("credential: ended as %u/%u/%u with %d supplementary group\n", real,
           effective, saved, (int)getgroups(0, NULL));
    /* No apostrophes in this line: it is the marker the harness waits for, and
     * the harness is handed it through a shell word. */
    printf("credential: a process becomes only what it already is, gives the "
           "privilege up when it says to, and hands what it has to its "
           "children\n");
    return 0;
}
