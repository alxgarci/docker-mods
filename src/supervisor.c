#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const int forwarded[] = {SIGHUP, SIGINT, SIGQUIT, SIGTERM};
static volatile sig_atomic_t cancellation;
static volatile sig_atomic_t encoder_pid;

static void forward_signal(int signal_number)
{
    int saved_errno = errno;
    cancellation = signal_number;
    if (encoder_pid > 0)
        kill(encoder_pid, signal_number);
    errno = saved_errno;
}

static bool media_segment(const char *name)
{
    if (strncmp(name, "media-", 6) != 0)
        return false;
    const char *number = name + 6;
    size_t digits = strspn(number, "0123456789");
    return digits > 0 && strcmp(number + digits, ".ts") == 0;
}

static bool existing_segment(void)
{
    DIR *directory = opendir(".");
    if (!directory)
        return true;

    bool seen = false;
    struct dirent *entry;
    errno = 0;
    while ((entry = readdir(directory))) {
        if (media_segment(entry->d_name)) {
            seen = true;
            break;
        }
    }
    seen = seen || errno != 0;
    closedir(directory);
    return seen;
}

static bool segment_event(int watch)
{
    _Alignas(struct inotify_event) char buffer[8192];
    for (;;) {
        ssize_t size = read(watch, buffer, sizeof(buffer));
        if (size < 0 && errno == EINTR)
            continue;
        if (size <= 0)
            return size == 0 || errno != EAGAIN;

        for (size_t offset = 0; offset < (size_t)size;) {
            const struct inotify_event *event = (const void *)(buffer + offset);
            if ((event->mask & (IN_Q_OVERFLOW | IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF)) ||
                (event->len && media_segment(event->name)))
                return true;
            offset += sizeof(*event) + event->len;
        }
    }
}

static bool encoder_error(const char *line)
{
    if (strcasestr(line, "broken pipe") || strcasestr(line, "immediate exit") ||
        strcasestr(line, "signal received") || strcasestr(line, "muxer"))
        return false;

    if (strcasestr(line, "vaSyncSurface") || strcasestr(line, "vaSyncBuffer") ||
        strcasestr(line, "VA_STATUS_ERROR"))
        return strcasestr(line, "fail") || strcasestr(line, "error");

    if (!strcasestr(line, "hevc_vaapi"))
        return false;
    return strcasestr(line, "failed to create") || strcasestr(line, "failed to end") ||
           strcasestr(line, "failed to begin") || strcasestr(line, "failed to write") ||
           strcasestr(line, "failed to sync") || strcasestr(line, "failed to map") ||
           strcasestr(line, "failed to encode") || strcasestr(line, "failed to upload") ||
           strcasestr(line, "not supported") || strcasestr(line, "no usable encoding") ||
           strcasestr(line, "error initializing") || strcasestr(line, "invalid argument");
}

struct diagnostics {
    char line[4096];
    size_t used;
    bool encoder_failed;
};

static bool read_diagnostics(int fd, struct diagnostics *diagnostics)
{
    char buffer[4096];
    ssize_t size;
    while ((size = read(fd, buffer, sizeof(buffer))) > 0) {
        for (ssize_t index = 0; index < size; index++) {
            if (buffer[index] == '\n') {
                diagnostics->line[diagnostics->used] = '\0';
                diagnostics->encoder_failed |= encoder_error(diagnostics->line);
                diagnostics->used = 0;
            } else if (diagnostics->used + 1 < sizeof(diagnostics->line)) {
                diagnostics->line[diagnostics->used++] = buffer[index];
            }
        }

        for (ssize_t offset = 0; offset < size;) {
            ssize_t written = write(STDERR_FILENO, buffer + offset, (size_t)(size - offset));
            if (written > 0)
                offset += written;
            else if (written == 0 || errno != EINTR)
                break;
        }
    }
    return size == 0;
}

static void execute(const char *original, char **args)
{
    execv(original, args);
    perror("[plex-vdenc] exec Plex Transcoder");
    _exit(127);
}

static bool abnormal_crash(int status)
{
    if (!WIFSIGNALED(status))
        return false;
    int number = WTERMSIG(status);
    return number == SIGSEGV || number == SIGBUS || number == SIGABRT || number == SIGILL;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--version") == 0) {
        puts("plex-vdenc-supervisor 3");
        return 0;
    }
    if (argc < 4)
        return 2;

    const char *original = argv[1];
    char **standard = argv + 2;
    const char *index_argument = argv[3];
    char *end;
    long insert = strtol(index_argument, &end, 10);
    int count = argc - 4;
    // Restore argv[0] and remove the private index argument.
    memmove(standard + 1, argv + 4, (size_t)(count + 1) * sizeof(*argv));
    if (end == index_argument || *end || insert < 0 || insert > count)
        execute(original, standard);

    char *low_power[count + 4];
    int next = 0;
    low_power[next++] = standard[0];
    for (int index = 0; index <= count; index++) {
        if (index == insert) {
            low_power[next++] = "-low_power";
            low_power[next++] = "1";
        }
        if (index < count) {
            char *argument = standard[index + 1];
            if (index > 0 && strcmp(standard[index], "-loglevel") == 0 && strcmp(argument, "quiet") == 0)
                argument = "error";
            low_power[next++] = argument;
        }
    }
    low_power[next] = NULL;

    int watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (watch < 0 || inotify_add_watch(watch, ".", IN_CREATE | IN_MOVED_TO | IN_DELETE |
                                      IN_MOVED_FROM | IN_DELETE_SELF | IN_MOVE_SELF) < 0)
        execute(original, low_power);
    bool published = existing_segment();

    int errors[2];
    if (pipe2(errors, O_CLOEXEC) < 0 || fcntl(errors[0], F_SETFL, O_NONBLOCK) < 0)
        execute(original, low_power);

    pid_t parent = getppid();
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0)
        execute(original, low_power);
    if (getppid() != parent)
        return 1;

    sigset_t signals, previous;
    sigemptyset(&signals);
    for (size_t index = 0; index < sizeof(forwarded) / sizeof(*forwarded); index++)
        sigaddset(&signals, forwarded[index]);
    sigprocmask(SIG_BLOCK, &signals, &previous);
    struct sigaction action = {.sa_handler = forward_signal};
    sigemptyset(&action.sa_mask);
    for (size_t index = 0; index < sizeof(forwarded) / sizeof(*forwarded); index++)
        sigaction(forwarded[index], &action, NULL);

    pid_t supervisor = getpid();
    pid_t child = fork();
    if (child <= 0) {
        if (child == 0 && (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != supervisor))
            _exit(1);
        for (size_t index = 0; index < sizeof(forwarded) / sizeof(*forwarded); index++)
            signal(forwarded[index], SIG_DFL);
        sigprocmask(SIG_SETMASK, &previous, NULL);
        if (child < 0)
            execute(original, low_power);
        if (dup2(errors[1], STDERR_FILENO) < 0)
            _exit(1);
        close(errors[0]);
        close(errors[1]);
        execute(original, low_power);
    }

    encoder_pid = child;
    close(errors[1]);
    signal(SIGPIPE, SIG_IGN);
    sigprocmask(SIG_SETMASK, &previous, NULL);

    struct diagnostics diagnostics = {0};
    struct pollfd poller = {.fd = errors[0], .events = POLLIN};
    int status;
    for (;;) {
        if (poll(&poller, 1, 200) > 0 && read_diagnostics(errors[0], &diagnostics))
            poller.fd = -1;
        sigprocmask(SIG_BLOCK, &signals, NULL);
        pid_t finished = waitpid(child, &status, WNOHANG);
        if (finished != 0)
            encoder_pid = 0;
        sigprocmask(SIG_SETMASK, &previous, NULL);
        if (finished == child)
            break;
        if (finished < 0)
            return 1;
    }
    read_diagnostics(errors[0], &diagnostics);
    diagnostics.line[diagnostics.used] = '\0';
    diagnostics.encoder_failed |= encoder_error(diagnostics.line);
    close(errors[0]);

    int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    bool failed_encoding = abnormal_crash(status) || (WIFEXITED(status) && diagnostics.encoder_failed);
    if (cancellation || exit_code == 0 || !failed_encoding)
        return cancellation ? 128 + cancellation : exit_code;

    published = published || segment_event(watch) || existing_segment();
    close(watch);
    if (published) {
        fputs("[plex-vdenc] Encoder failed after segment output. No retry for this job.\n", stderr);
        return exit_code;
    }
    fputs("[plex-vdenc] Encoder failed before segment output. Retrying once in standard mode.\n", stderr);
    sigprocmask(SIG_BLOCK, &signals, NULL);
    if (cancellation)
        return 128 + cancellation;
    for (size_t index = 0; index < sizeof(forwarded) / sizeof(*forwarded); index++)
        signal(forwarded[index], SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
    sigprocmask(SIG_SETMASK, &previous, NULL);
    execute(original, standard);
}
