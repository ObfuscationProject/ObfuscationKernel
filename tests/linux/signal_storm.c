// Guest program: handlers run while the program does nothing but system calls.
// An interval timer and a second process send signals; each may arrive at the
// moment a turn ends during a call. Every handler must run, no call may be
// lost, and nothing may end the process. Prints one line and exits with 0.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile sig_atomic_t alarms, posts, wrong;
static char altstack[65536];

static void on_alarm(int number)
{
    const int saved = errno;
    wrong |= number != SIGALRM || getppid() <= 0;
    ++alarms;
    errno = saved;
}

static void on_post(int number, siginfo_t* info, void* context)
{
    wrong |= number != SIGUSR1 || info->si_signo != SIGUSR1 || !context;
    ++posts;
}

static long long now(void)
{
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time))
    {
        return -1;
    }
    return time.tv_sec * 1000000000ll + time.tv_nsec;
}

static int fail(const char* what)
{
    printf("SIGNAL_STORM fail=%s errno=%d\n", what, errno);
    return 1;
}

int main(int count, char** arguments)
{
    const long seconds = count > 1 ? strtol(arguments[1], NULL, 10) : 10;
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = on_alarm;
    action.sa_flags = SA_RESTART;
    stack_t stack = {.ss_sp = altstack, .ss_size = sizeof(altstack)};
    if (sigaltstack(&stack, NULL) || sigaction(SIGALRM, &action, NULL))
    {
        return fail("setup");
    }
    action.sa_sigaction = on_post;
    action.sa_flags = SA_RESTART | SA_SIGINFO | SA_ONSTACK;
    int pipes[2];
    if (sigaction(SIGUSR1, &action, NULL) || pipe(pipes))
    {
        return fail("setup");
    }
    const pid_t parent = getpid();
    const pid_t child = fork();
    if (child < 0)
    {
        return fail("fork");
    }
    if (!child)
    {
        // Sleeps end turns of the parent; so does every kill.
        const struct timespec pause = {.tv_nsec = 700000};
        while (!kill(parent, SIGUSR1))
        {
            nanosleep(&pause, NULL);
        }
        _exit(0);
    }
    const struct itimerval timer = {.it_interval = {.tv_usec = 1000}, .it_value = {.tv_usec = 1000}};
    if (setitimer(ITIMER_REAL, &timer, NULL))
    {
        return fail("setitimer");
    }
    unsigned long long calls = 0;
    const long long end = now() + seconds * 1000000000ll;
    while (now() < end)
    {
        for (unsigned turn = 0; turn < 256; ++turn)
        {
            unsigned char byte = (unsigned char)calls, back = 0;
            if (getppid() <= 0 || write(pipes[1], &byte, 1) != 1 || read(pipes[0], &back, 1) != 1 || back != byte)
            {
                return fail("call");
            }
            ++calls;
        }
    }
    const struct itimerval off = {0};
    if (setitimer(ITIMER_REAL, &off, NULL) || kill(child, SIGKILL) || waitpid(child, NULL, 0) != child)
    {
        return fail("teardown");
    }
    if (wrong || alarms < seconds * 10 || posts < seconds * 10)
    {
        printf("SIGNAL_STORM fail=handlers alarms=%d posts=%d wrong=%d\n", (int)alarms, (int)posts, (int)wrong);
        return 1;
    }
    printf("SIGNAL_STORM ok alarms=%d posts=%d calls=%llu\n", (int)alarms, (int)posts, calls);
    return 0;
}
