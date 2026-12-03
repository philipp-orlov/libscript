// sstep.c: exact instruction counts of a running program, where samples cannot tell (they gather at stalls).
// Build: cc -O2 -o sstep sstep.c. Use: sstep DELAY_MS STEPS OUT program args... (arm64 Linux).
// The program runs for DELAY_MS, then STEPS instructions of its main thread run one at a time (ptrace). OUT gets the pc of
// each, one a line, in hex. About 150,000 steps a second. Read OUT with sstep.py.
#define _GNU_SOURCE
#include <elf.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>
#include <asm/ptrace.h>

int main(int argc, char** argv)
{
    if (argc < 5) {
        fprintf(stderr, "usage: sstep DELAY_MS STEPS OUT program args...\n");
        return 2;
    }
    const long delay = atol(argv[1]), steps = atol(argv[2]);
    const pid_t p = fork();
    if (!p) {
        execvp(argv[4], argv + 4);
        _exit(127);
    }
    usleep((useconds_t)(delay * 1000));
    if (ptrace(PTRACE_SEIZE, p, 0, 0)) {
        perror("PTRACE_SEIZE");
        return 1;
    }
    ptrace(PTRACE_INTERRUPT, p, 0, 0);
    int st;
    waitpid(p, &st, 0);
    unsigned long long* pcs = malloc(sizeof(*pcs) * (size_t)steps);
    long n = 0;
    struct user_pt_regs r;
    struct iovec io = {&r, sizeof r};
    for (; pcs && n < steps; ++n) {
        if (ptrace(PTRACE_GETREGSET, p, NT_PRSTATUS, &io))
            break;
        pcs[n] = r.pc;
        if (ptrace(PTRACE_SINGLESTEP, p, 0, 0) || waitpid(p, &st, 0) < 0 || WIFEXITED(st))
            break;
    }
    FILE* f = fopen(argv[3], "w");
    for (long i = 0; f && i < n; ++i)
        fprintf(f, "%llx\n", pcs[i]);
    if (f)
        fclose(f);
    kill(p, SIGKILL);
    fprintf(stderr, "sstep: %ld instructions\n", n);
    return f ? 0 : 1;
}
