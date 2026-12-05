/* The graphical session: what a machine somebody looks at is handed to. */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <signal.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Where the machine's parts are, named as the disk has them. */
#define UDEV_DAEMON "/usr/lib/systemd/systemd-udevd"
#define UDEV_ADMIN "/usr/bin/udevadm"
#define UDEV_CONTROL "/run/udev/control"
#define UDEV_DATA "/run/udev"
#define COMPOSITOR "/usr/bin/weston"
#define UMBRIEL "/usr/bin/umbriel"
#define GREETD "/usr/bin/greetd"
#define GREETER_RUNTIME_DIR "/run/aether-greeter"
#define NOCTALIA "/usr/bin/noctalia"
#define CONFIG_FILE "/etc/weston.ini"
#define RUNTIME_DIR "/run/aether-session"
#define BUS_SOCKET RUNTIME_DIR "/bus"
#define BUS_ADDRESS "unix:path=" BUS_SOCKET
#define SYSTEM_BUS_SOCKET "/run/dbus/system_bus_socket"
#define DRM_DIR "/dev/dri"
#define WAYLAND_SOCKET RUNTIME_DIR "/wayland-0"
#define WAYLAND_DISPLAY_NAME "wayland-0"
#define XWAYLAND_DISPLAY_NAME ":0"
#define SHELL "/bin/bash"

/* Which renderer the compositor composites with, and the one command-line word
 * that decides whether this machine's GPU is used for anything. */
#define COMPOSITOR_RENDERER "gl"

/* What the compositor is by default, and what runs in it. */
#define DEFAULT_SHELL "desktop"

/* How long a step waits for the one under it, in tenths of a second. */
#define UDEV_BOUND_TENTHS 100
/* A GPU driver is a program of its own, and NVIDIA's boots firmware first. */
#define DRM_BOUND_TENTHS 600
#define COMPOSITOR_BOUND_TENTHS 1200

/* Every step below announces itself, and the announcements are not decoration:
 * this is a machine with one console and no other way to ask what happened, and
 * a session that stops between two of these lines has said which step it
 * stopped in. */
static void say(const char *text) {
    (void)fprintf(stdout, "session: %s\n", text);
    (void)fflush(stdout);
}

static void say_number(const char *text, long number) {
    (void)fprintf(stdout, "session: %s %ld\n", text, number);
    (void)fflush(stdout);
}

/* The same, to the console's error side, for the things that are going wrong.
 */
static void complain(const char *text) {
    (void)fprintf(stderr, "session: %s: %s\n", text, strerror(errno));
    (void)fflush(stderr);
}

/* Keep a child's Wayland server and bus alive while it shuts down. A child
 * that cannot finish must not prevent greetd from showing the next login. */
static void stop_child(pid_t child) {
    if (child <= 0)
        return;
    pid_t ended = waitpid(child, NULL, WNOHANG);
    if (ended == child || (ended < 0 && errno == ECHILD))
        return;
    if (kill(child, SIGTERM) < 0 && errno != ESRCH)
        complain("cannot stop a desktop child");
    for (unsigned int attempt = 0; attempt < 100; ++attempt) {
        ended = waitpid(child, NULL, WNOHANG);
        if (ended == child || (ended < 0 && errno == ECHILD))
            return;
        if (ended < 0 && errno != EINTR)
            break;
        struct timespec pause = {.tv_nsec = 100000000};
        (void)nanosleep(&pause, NULL);
    }
    (void)kill(child, SIGKILL);
    while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {
    }
}

/* Whether `path` is there and is a socket -- the shape both waits below are
 * about. */
static bool socket_is_there(const char *path) {
    struct stat status;
    if (stat(path, &status) != 0)
        return false;
    return S_ISSOCK(status.st_mode);
}

/* Wait for a socket, in tenths of a second. False when it did not appear. */
static bool wait_for_socket(const char *path, int tenths) {
    for (int waited = 0; waited < tenths; ++waited) {
        if (socket_is_there(path))
            return true;
        (void)usleep(100000);
    }
    return false;
}

static bool card_is_there(bool report) {
    DIR *dir = opendir(DRM_DIR);
    if (!dir) {
        if (report)
            complain("cannot open " DRM_DIR);
        return false;
    }
    bool found = false;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (entry == NULL) {
            if (report && errno != 0)
                complain("cannot read " DRM_DIR);
            break;
        }
        const char *name = entry->d_name;
        if (strncmp(name, "card", 4) || !name[4] ||
            name[4 + strspn(name + 4, "0123456789")])
            continue;
        struct stat status;
        if (fstatat(dirfd(dir), name, &status, 0) != 0) {
            if (report)
                complain(name);
            continue;
        }
        if (S_ISCHR(status.st_mode)) {
            (void)fprintf(stdout, "session: found %s/%s\n", DRM_DIR, name);
            (void)fflush(stdout);
            found = true;
            break;
        }
    }
    closedir(dir);
    return found;
}

/* The same wait for the compositor, ended early by the compositor itself: a
 * child that has exited has no socket to bind and nothing to wait for, and the
 * bound above is only there for one that is alive and stuck. */
static bool wait_for_compositor(const char *path, pid_t compositor,
                                int tenths) {
    for (int waited = 0; waited < tenths; ++waited) {
        if (socket_is_there(path))
            return true;
        int status = 0;
        if (waitpid(compositor, &status, WNOHANG) == compositor) {
            if (WIFSIGNALED(status))
                say_number("child exited before binding its socket, signal", WTERMSIG(status));
            else if (WIFEXITED(status))
                say_number("child exited before binding its socket, status", WEXITSTATUS(status));
            return false;
        }
        (void)usleep(100000);
    }
    return false;
}

/* Start a program and do not wait for it. */
static pid_t start(char *const argv[]) {
    pid_t child = fork();
    if (child != 0)
        return child;
    execvp(argv[0], argv);
    /* Nothing below runs in a session whose compositor cannot be started, so
     * this says so where the console is and stops: the parent finds out by the
     * child being gone. */
    complain(argv[0]);
    _exit(127);
}

/* Start a program and wait for it. */
static bool run(char *const argv[]) {
    pid_t child = start(argv);
    if (child < 0) {
        complain("cannot fork");
        return false;
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR)
            return false;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* Capture the discovery messages in the session log while the display is
 * still unavailable. */
static void log_drm_probe(void) {
    char *const probe[] = {"/bin/sh", "-c",
                           "/usr/bin/dmesg --color=never | "
                           "/usr/bin/grep -F 'drm: display/'",
                           NULL};
    (void)run(probe);
}

static bool wait_for_card(void) {
    for (int waited = 0; waited < DRM_BOUND_TENTHS; ++waited) {
        bool report = waited == 100;
        if (card_is_there(report))
            return true;
        if (report) {
            say("still waiting for a DRM primary node");
            log_drm_probe();
        }
        (void)usleep(100000);
    }
    return card_is_there(true);
}

/* The session is over, and a person is left in front of a machine that is not
 * the one they expected. */
static void hand_over_to_a_shell(void) {
    say("here is a shell");
    char *const argv[] = {(char *)SHELL, (char *)"--noprofile",
                          (char *)"--norc", (char *)"-i", NULL};
    execv(argv[0], argv);
    _exit(1);
}

int main(int argc, char **argv) {
    /* greetd launches only the authenticated desktop. System services and
     * mounts belong to the outer session and must survive a logout. */
    bool desktop = argc == 2 && strcmp(argv[1], "--desktop") == 0;
    bool managed = argc == 2 && strcmp(argv[1], "--managed") == 0;
    bool system_services = !desktop && !managed;
    if (argc != 1 && !desktop && !managed) {
        say("usage: aether-session [--desktop|--managed]");
        return 1;
    }
    const char *selection = getenv("AETHER_COMPOSITOR");
    if (selection == NULL || *selection == 0)
        selection = "umbriel";
    bool umbriel = strcmp(selection, "umbriel") == 0;
    bool greeter = !desktop && strcmp(selection, "greeter") == 0;
    if (!umbriel && !greeter && strcmp(selection, "weston") != 0) {
        say("AETHER_COMPOSITOR must be umbriel, weston or greeter");
        return 1;
    }
    /* The programs that search, and the ones the compositor starts for itself.
     */
    (void)setenv("PATH", "/bin:/usr/bin:/sbin:/usr/sbin", 1);
    if (!desktop)
        (void)setenv("HOME", "/root", 1);
    (void)setenv("TERM", "vt100", 1);

    /* 1. */
    if (system_services && mount("tmpfs", "/run", "tmpfs", 0, "") != 0) {
        complain("cannot mount a tmpfs on /run");
        return 1;
    }
    if (mkdir(UDEV_DATA, 0755) != 0 && errno != EEXIST) {
        complain("cannot make " UDEV_DATA);
        return 1;
    }
    /* POSIX shm objects are shared tmpfs files used for Wayland format
     * tables and client buffers. Keep them independent of the root disk. */
    if (system_services &&
        ((mkdir("/dev/shm", 01777) != 0 && errno != EEXIST) ||
         mount("tmpfs", "/dev/shm", "tmpfs", 0, "") != 0 ||
         chmod("/dev/shm", 01777) != 0)) {
        complain("cannot prepare /dev/shm");
        return 1;
    }

    /* 2. */
    if (system_services) {
        char *const udev[] = {(char *)UDEV_DAEMON, NULL};
        pid_t udevd = start(udev);
        if (udevd < 0) {
            complain("cannot fork");
            return 1;
        }
        say_number("started the udev daemon as pid", (long)udevd);

        if (!wait_for_socket(UDEV_CONTROL, UDEV_BOUND_TENTHS)) {
            say("the udev daemon never bound its control socket");
            hand_over_to_a_shell();
        }

        /* And the devices themselves. */
        char *const settle[] = {(char *)UDEV_ADMIN, (char *)"settle",
                                (char *)"--timeout=20", NULL};
        if (!run(settle))
            say("the udev daemon did not work through the devices");
    }

    /* 3. */
    if (mkdir(RUNTIME_DIR, 0700) != 0 && errno != EEXIST) {
        complain("cannot make " RUNTIME_DIR);
        hand_over_to_a_shell();
    }
    if (chmod(RUNTIME_DIR, 0700) != 0) {
        complain("cannot set the mode of " RUNTIME_DIR);
        hand_over_to_a_shell();
    }

    /* The seat, and the one arrangement of libseat this machine can keep. */
    (void)setenv("LIBSEAT_BACKEND", "noop", 1);
    (void)setenv("XDG_RUNTIME_DIR", RUNTIME_DIR, 1);
    (void)setenv("XDG_SESSION_TYPE", "wayland", 1);
    (void)setenv("XDG_CURRENT_DESKTOP", umbriel ? "umbriel" : selection, 1);
    (void)setenv("XDG_SESSION_DESKTOP", selection, 1);
    (void)unsetenv("WAYLAND_DISPLAY");
    (void)unsetenv("WAYLAND_SOCKET");

    /* System services use the stock D-Bus configuration, including its
     * capability and identity transition. */
    pid_t system_bus = -1;
    pid_t network_manager = -1;
    pid_t login_manager = -1;
    if (system_services) {
        if (mkdir("/run/dbus", 0755) == 0 || errno == EEXIST) {
            char *const system_bus_argv[] = {
                "/usr/bin/dbus-daemon", "--system",   "--nofork",
                "--nopidfile",          "--nosyslog", NULL};
            system_bus = start(system_bus_argv);
            if (system_bus > 0 &&
                wait_for_compositor(SYSTEM_BUS_SOCKET, system_bus,
                                    UDEV_BOUND_TENTHS)) {
                say("the system bus is up");
                const char *login = getenv("AETHER_LOGIND");
                if (login == NULL || strcmp(login, "none") != 0) {
                    const char *directories[] = {
                        "/run/systemd",         "/run/systemd/sessions",
                        "/run/systemd/seats",   "/run/systemd/users",
                        "/run/systemd/inhibit", "/run/systemd/shutdown",
                        "/var/lib/systemd",     "/var/lib/systemd/linger"};
                    bool prepared = true;
                    for (size_t i = 0;
                         i < sizeof(directories) / sizeof(directories[0]);
                         ++i) {
                        if (mkdir(directories[i], 0755) != 0 &&
                            errno != EEXIST) {
                            complain(directories[i]);
                            prepared = false;
                            break;
                        }
                    }
                    if (prepared) {
                        char *const logind[] = {
                            "/usr/lib/systemd/systemd-logind", NULL};
                        login_manager = start(logind);
                        if (login_manager > 0)
                            say_number("started systemd-logind as pid",
                                       (long)login_manager);
                    }
                }
                const char *networking = getenv("AETHER_NETWORK_MANAGER");
                if (networking == NULL || strcmp(networking, "none") != 0) {
                    char *const manager[] = {"/usr/bin/NetworkManager",
                                             "--no-daemon", NULL};
                    network_manager = start(manager);
                    if (network_manager > 0)
                        say_number("started NetworkManager as pid",
                                   (long)network_manager);
                }
            } else {
                say("the system bus did not start; continuing the desktop");
            }
        } else {
            complain("cannot prepare /run/dbus");
        }
    }

    /* The shell's notifications, tray and service clients share a real
     * session bus. The daemon stays in the foreground so we can supervise it.
     */
    pid_t bus_daemon = -1;
    if (!greeter) {
        (void)setenv("DBUS_SESSION_BUS_ADDRESS", BUS_ADDRESS, 1);
        char *const bus[] = {
            "/usr/bin/dbus-daemon",   "--session", "--nofork", "--nopidfile",
            "--address=" BUS_ADDRESS, NULL};
        bus_daemon = start(bus);
        if (bus_daemon < 0 ||
            !wait_for_compositor(BUS_SOCKET, bus_daemon, UDEV_BOUND_TENTHS)) {
            say("the session bus did not start");
            if (desktop || managed) {
                stop_child(bus_daemon);
                return 1;
            }
            hand_over_to_a_shell();
        }
    }
    /* The compositor's configuration, named for the compositor on its command
     * line below and for its clients through the environment. */
    (void)setenv("WESTON_CONFIG_FILE", CONFIG_FILE, 1);

    /* Which shell the compositor loads. See `DEFAULT_SHELL`. */
    const char *shell = getenv("AETHER_SHELL");
    if (shell == NULL || *shell == 0)
        shell = umbriel ? "noctalia" : DEFAULT_SHELL;
    if (umbriel && strcmp(shell, "noctalia") != 0 &&
        strcmp(shell, "none") != 0) {
        say("Umbriel's AETHER_SHELL must be noctalia or none");
        hand_over_to_a_shell();
    }
    char shell_option[64];
    (void)snprintf(shell_option, sizeof(shell_option), "--shell=%s", shell);

    /* The boot does not wait for drivers, so a slow card can arrive after this
     * point. A machine without one fails below, as it always did, only later:
     * nothing tells "still starting" from "not there". */
    if (!card_is_there(false)) {
        say("waiting for the graphics card");
        if (wait_for_card()) {
            /* The compositor finds the card through udev, not by its path. */
            char *const settle[] = {(char *)UDEV_ADMIN, (char *)"settle",
                                    (char *)"--timeout=20", NULL};
            if (!run(settle))
                say("the udev daemon did not work through the card");
        } else {
            say("no graphics card appeared");
            log_drm_probe();
        }
    }

    say("starting the compositor");
    char *const weston[] = {(char *)COMPOSITOR,
                            (char *)"--backend=drm",
                            shell_option,
                            (char *)"--renderer=" COMPOSITOR_RENDERER,
                            (char *)"--socket=" WAYLAND_DISPLAY_NAME,
                            (char *)"--config=" CONFIG_FILE,
                            NULL};
    char *const umbriel_argv[] = {(char *)UMBRIEL, NULL};
    char *const greeter_argv[] = {(char *)GREETD, "--config",
                                  "/etc/greetd/config.toml", NULL};
    const char *wayland_socket = WAYLAND_SOCKET;
    if (greeter) {
        struct passwd *account = getpwnam("greeter");
        if (account == NULL) {
            say("the greeter account is missing");
            hand_over_to_a_shell();
        }
        if ((mkdir(GREETER_RUNTIME_DIR, 0700) != 0 && errno != EEXIST) ||
            chown(GREETER_RUNTIME_DIR, account->pw_uid, account->pw_gid) != 0 ||
            chmod(GREETER_RUNTIME_DIR, 0700) != 0) {
            complain("cannot prepare the greeter runtime directory");
            hand_over_to_a_shell();
        }
        if ((mkdir(account->pw_dir, 0700) != 0 && errno != EEXIST) ||
            chown(account->pw_dir, account->pw_uid, account->pw_gid) != 0 ||
            chmod(account->pw_dir, 0700) != 0) {
            complain("cannot prepare the greeter home directory");
            hand_over_to_a_shell();
        }
        wayland_socket = GREETER_RUNTIME_DIR "/" WAYLAND_DISPLAY_NAME;
    }
    if (umbriel) {
        (void)setenv("WLR_BACKENDS", "drm,libinput", 0);
        (void)setenv("WLR_RENDERER", "gles2", 0);
        say("selected Umbriel");
    } else if (greeter) {
        (void)setenv("NOCTALIA_GREETER_LOG", "stderr", 0);
        say("selected Noctalia greeter compositor");
    } else {
        say("selected Weston");
    }
    pid_t compositor = start(umbriel   ? umbriel_argv
                             : greeter ? greeter_argv
                                       : weston);
    if (compositor < 0) {
        complain("cannot fork");
        hand_over_to_a_shell();
    }

    /* The compositor is up when it has bound its socket: the backend is loaded,
     * the shell is loaded, and the display is being serviced. */
    if (!wait_for_compositor(wayland_socket, compositor,
                             COMPOSITOR_BOUND_TENTHS)) {
        say("the compositor never bound its socket");
        if (greeter) {
            char *const log[] = {"/usr/bin/cat",
                                 GREETER_RUNTIME_DIR "/session.log", NULL};
            (void)run(log);
        }
        if (desktop || managed) {
            stop_child(compositor);
            stop_child(bus_daemon);
            return 1;
        }
        hand_over_to_a_shell();
    }
    say("the compositor is up");
    if (greeter) {
        /* greetd supplies its actual socket path to the greeter via PAM.
         * A test/diagnostic client uses the greeter's Wayland runtime. */
        (void)setenv("XDG_RUNTIME_DIR", GREETER_RUNTIME_DIR, 1);
        say_number("started greetd as pid", (long)compositor);
    }

    /* A moment between the socket and the client. */
    (void)usleep(500000);

    (void)setenv("WAYLAND_DISPLAY", WAYLAND_DISPLAY_NAME, 1);
    (void)setenv("DISPLAY", XWAYLAND_DISPLAY_NAME, 1);
    pid_t desktop_shell = -1;
    if (umbriel && strcmp(shell, "noctalia") == 0) {
        char *const noctalia[] = {(char *)NOCTALIA, NULL};
        desktop_shell = start(noctalia);
        if (desktop_shell < 0) {
            complain("cannot start Noctalia");
            hand_over_to_a_shell();
        }
        say_number("started Noctalia as pid", (long)desktop_shell);
    }

    /* And here the session stays. */
    for (;;) {
        int status = 0;
        pid_t ended = waitpid(-1, &status, 0);
        if (ended < 0) {
            if (errno == EINTR)
                continue;
            complain("cannot wait");
            break;
        }
        /* The udev daemon is not waited on -- it runs for the life of the
         * machine and nothing it does ends the session -- but a wait that
         * returns for any other child is a wait that was interrupted, and going
         * round again is the answer to both. */
        if (ended != compositor && ended != desktop_shell &&
            ended != bus_daemon && ended != system_bus &&
            ended != network_manager && ended != login_manager)
            continue;
        if (ended == system_bus || ended == network_manager ||
            ended == login_manager) {
            say(ended == system_bus      ? "the system bus exited"
                : ended == login_manager ? "systemd-logind exited"
                                         : "NetworkManager exited");
            if (WIFSIGNALED(status))
                say_number("killed by signal", (long)WTERMSIG(status));
            else
                say_number("with status", (long)WEXITSTATUS(status));
            continue;
        }
        if (ended == compositor)
            say("the compositor exited");
        else if (ended == desktop_shell)
            say("Noctalia exited");
        else if (ended == bus_daemon)
            say("the session bus exited");
        else
            say("other process exited");
        if (WIFSIGNALED(status))
            say_number("killed by signal", (long)WTERMSIG(status));
        else
            say_number("with status", (long)WEXITSTATUS(status));
        break;
    }
    if (desktop || managed) {
        /* Returning to greetd logs out. Release the compositor and bus so
         * the next greeter can acquire the display and bind its sockets. */
        stop_child(desktop_shell);
        stop_child(compositor);
        stop_child(bus_daemon);
        while (waitpid(-1, NULL, 0) > 0 || errno == EINTR) {
        }
        return managed ? 1 : 0;
    }
    hand_over_to_a_shell();
    return 1;
}
