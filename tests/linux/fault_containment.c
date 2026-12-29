// Guest program: whatever a child does with its own processor state ends in
// that child. Each case runs in a process of its own and the parent goes on.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <stdint.h>
#include <stdio.h>

static volatile sig_atomic_t alarms;
static unsigned char bytes[64] __attribute__((aligned(64)));

static void on_alarm(int number)
{
    alarms += number == SIGALRM;
}

static void spin(void)
{
    // Many timer ticks and a few handlers with the state in place.
    const struct itimerval timer = {.it_interval = {.tv_usec = 5000}, .it_value = {.tv_usec = 5000}};
    struct timespec begin, now;
    clock_gettime(CLOCK_MONOTONIC, &begin);
    setitimer(ITIMER_REAL, &timer, NULL);
    do
    {
        for (volatile unsigned i = 0; i < 200000; ++i)
        {
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (now.tv_sec - begin.tv_sec < 2 || alarms < 3);
}

static void processor_state(void)
{
#if defined(__powerpc__)
    __asm__ volatile("mtspr 512, %0" : : "r"(0x00c00080u)); // reserved SPEFSCR bits
#elif defined(__x86_64__) || defined(__i386__)
    uint32_t control = 0x9fc0; // FTZ and DAZ, as -ffast-math sets them
    __asm__ volatile("ldmxcsr %0; pushf; orl $0x4000, (%%"
#ifdef __x86_64__
                     "rsp"
#else
                     "esp"
#endif
                     "); popf"
                     :
                     : "m"(control)
                     : "memory", "cc");
#elif defined(__arm__) && defined(__ARM_ARCH) && __ARM_ARCH == 7
    // Little endian returns with the next trap: no memory access in between.
    __asm__ volatile("setend be; mov r7, #20; svc 0; setend le" : : : "r0", "r7", "memory");
#endif
    spin();
    _exit(0);
}

static void misaligned_atomic(void)
{
    volatile uint32_t* word = (volatile uint32_t*)(bytes + 1);
    __atomic_fetch_add(word, 1, __ATOMIC_SEQ_CST);
    _exit(0);
}

static void handled_misaligned_atomic(void)
{
    struct sigaction action = {.sa_handler = _exit};
    sigaction(SIGBUS, &action, NULL);
    sigaction(SIGSEGV, &action, NULL);
    misaligned_atomic();
}

static int run(const char* name, void (*body)(void), int must_live)
{
    const pid_t child = fork();
    if (!child)
    {
        body();
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child)
    {
        printf("FAULT_CONTAINMENT fail=%s errno=%d\n", name, errno);
        return 1;
    }
    printf("FAULT_CONTAINMENT case=%s status=0x%x\n", name, status);
    if (must_live && status)
    {
        printf("FAULT_CONTAINMENT fail=%s\n", name);
        return 1;
    }
    return 0;
}

int main(void)
{
    const struct sigaction action = {.sa_handler = on_alarm, .sa_flags = SA_RESTART};
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (sigaction(SIGALRM, &action, NULL) || run("processor-state", processor_state, 1)
        || run("misaligned-atomic", misaligned_atomic, 0) || run("handled-misaligned", handled_misaligned_atomic, 0))
    {
        return 1;
    }
    puts("FAULT_CONTAINMENT ok");
    return 0;
}
