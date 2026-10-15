/* The second name a file may have, from the end a program is at. */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;

static void complain(const char *what) {
    printf("link: %s failed: %s\n", what, strerror(errno));
    ++failures;
}

static const char source[] = "/tmp/link-source";
static const char alias[] = "/tmp/link-alias";
static const char third[] = "/tmp/link-third";
static const char text[] = "a second name is the same file\n";

/* Whether a name opens onto exactly the bytes this program wrote, which is the
 * question a copy answers differently from a link. */
static void check_bytes(const char *path) {
    int descriptor = open(path, O_RDONLY);
    if (descriptor < 0) {
        complain(path);
        return;
    }
    char buffer[64];
    ssize_t count = read(descriptor, buffer, sizeof(buffer) - 1);
    (void)close(descriptor);
    if (count != (ssize_t)(sizeof(text) - 1) ||
        memcmp(buffer, text, sizeof(text) - 1) != 0) {
        printf("link: %s does not hold the bytes that were written\n", path);
        ++failures;
    }
}

int main(void) {
    /* A run that starts on a machine where one of these is already there is a
     * machine this program did not make, and the names are its own. */
    (void)unlink(source);
    (void)unlink(alias);
    (void)unlink(third);

    int descriptor = open(source, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (descriptor < 0) {
        complain("open");
        return 1;
    }
    if (write(descriptor, text, sizeof(text) - 1) !=
        (ssize_t)(sizeof(text) - 1))
        complain("write");
    (void)close(descriptor);

    struct stat first;
    if (stat(source, &first) != 0) {
        complain("stat");
        return 1;
    }

    /* The link, and what it is. */
    if (link(source, alias) != 0) {
        complain("link");
        return failures != 0;
    }
    struct stat second;
    if (stat(alias, &second) != 0) {
        complain("stat of the second name");
        return failures != 0;
    }
    /* The first name is asked again rather than remembered from before the
     * link: the copy taken a moment ago is a picture of a file with one name,
     * and what the two names have to agree about is the count they have now. */
    if (stat(source, &first) != 0) {
        complain("stat of the first name");
        return failures != 0;
    }
    if (second.st_ino != first.st_ino || second.st_dev != first.st_dev) {
        printf("link: the second name is a different file\n");
        ++failures;
    }
    if (second.st_nlink != 2 || first.st_nlink != 2) {
        printf("link: the file does not have two names (%lu and %lu)\n",
               (unsigned long)first.st_nlink, (unsigned long)second.st_nlink);
        ++failures;
    }
    if (second.st_size != first.st_size) {
        printf("link: the two names are not the same length\n");
        ++failures;
    }
    check_bytes(alias);

    /* A name in use is not replaced, and a directory does not get a second
     * parent. */
    errno = 0;
    if (link(source, alias) != -1 || errno != EEXIST) {
        complain("link onto a name that is in use");
    }
    errno = 0;
    if (link("/tmp", third) != -1 || errno != EPERM) {
        complain("link of a directory");
    }

    /* The other spelling, which is the one the C library's `link` is written
     * in terms of and the one a caller with an open directory uses. */
    if (linkat(AT_FDCWD, source, AT_FDCWD, third, 0) != 0) {
        complain("linkat");
    } else {
        check_bytes(third);
    }

    /* One name goes and the file stays: what is removed is a name, and the
     * count is what says so. */
    if (unlink(source) != 0)
        complain("unlink of the first name");
    struct stat remaining;
    if (stat(third, &remaining) != 0) {
        complain("stat after one name was removed");
    } else if (remaining.st_nlink != 2 || remaining.st_ino != first.st_ino) {
        printf("link: removing one name removed the wrong thing\n");
        ++failures;
    }
    check_bytes(third);

    (void)unlink(alias);
    (void)unlink(third);
    return failures != 0;
}
