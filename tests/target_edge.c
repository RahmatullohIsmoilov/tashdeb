/*
 * target_edge: the situations that make a debugger lose its breakpoints or
 * compute a wrong address. Run it as: target_edge <scenario>
 *
 *   exit     calls exit(7) inside a function that never returns
 *   recurse  qsort whose comparator calls qsort again through the same call site
 *   threads  two threads and then the main thread call the same function
 *   longjmp  leaves a function without returning from it, then exits with 3
 *   riprel   reads and writes a global variable
 *   tls      reads and writes a thread-local variable
 *   rep      rep movsb over 4096 bytes, repe cmpsb that stops early
 *   crash    writes to address 8
 *   caught   the same, but the program has a handler, which exits with 5
 *   flags    pushes RFLAGS and fails if it can see the debugger's trap flag
 *   syscall  makes a short system call three times
 *   spin     loops forever
 *   block    waits forever for another thread
 *   library  calls puts three times
 *   inside   crashes inside a library function
 *
 * A debugger finds the functions through td_edge_table: it searches the memory of
 * the stopped program for the magic text and reads the addresses behind it.
 */
#if defined(_MSC_VER)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <unistd.h>
#endif
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <x86intrin.h>
#endif

#if defined(_MSC_VER)
#define TD_NOINLINE __declspec(noinline)
#define TD_THREAD_LOCAL __declspec(thread)
#else
#define TD_NOINLINE __attribute__((noinline))
#define TD_THREAD_LOCAL __thread
#endif

/* Work the compiler can neither remove nor merge into a tail call. */
volatile int td_sink;

/* ---- exit ---- */

TD_NOINLINE void td_exit_inside(int code) {
    td_sink++;
    exit(code);
}

/* ---- recurse ---- */

TD_NOINLINE void td_before_sort(int depth) { td_sink += depth; }
TD_NOINLINE void td_after_sort(int depth) { td_sink -= depth; }

static int td_depth;
static int td_compare(const void* a, const void* b);

TD_NOINLINE void td_sort(int* values, size_t count) {
    const int depth = td_depth;
    td_before_sort(depth);
    qsort(values, count, sizeof(int), td_compare);
    td_after_sort(depth);
    td_sink++;
}

static int td_compare(const void* a, const void* b) {
    const int x = *(const int*)a;
    const int y = *(const int*)b;
    if (td_depth == 0) {
        int inner[3];
        inner[0] = 3;
        inner[1] = 1;
        inner[2] = 2;
        td_depth++;
        td_sort(inner, 3);
        td_depth--;
    }
    return (x > y) - (x < y);
}

/* ---- threads ---- */

#define TD_CALLS_PER_THREAD 200
volatile long td_shared_calls;

TD_NOINLINE void td_shared(int id) {
    td_sink = id;
#if defined(_WIN32)
    InterlockedIncrement(&td_shared_calls);
#else
    __sync_fetch_and_add(&td_shared_calls, 1);
#endif
}

#if defined(_WIN32)
static DWORD WINAPI td_thread(LPVOID argument) {
#else
static void* td_thread(void* argument) {
#endif
    int i;
    for (i = 0; i < TD_CALLS_PER_THREAD; ++i) {
        td_shared((int)(intptr_t)argument);
    }
    return 0;
}

static int td_run_threads(void) {
    int i;
#if defined(_WIN32)
    HANDLE threads[2];
    for (i = 0; i < 2; ++i) {
        threads[i] = CreateThread(NULL, 0, td_thread, (LPVOID)(intptr_t)(i + 1), 0, NULL);
        if (threads[i] == NULL) {
            return 1;
        }
    }
    WaitForMultipleObjects(2, threads, TRUE, INFINITE);
#else
    pthread_t threads[2];
    for (i = 0; i < 2; ++i) {
        if (pthread_create(&threads[i], NULL, td_thread, (void*)(intptr_t)(i + 1)) != 0) {
            return 1;
        }
    }
    for (i = 0; i < 2; ++i) {
        pthread_join(threads[i], NULL);
    }
#endif
    td_shared(0);
    return td_shared_calls == 2 * TD_CALLS_PER_THREAD + 1 ? 0 : 1;
}

/* ---- longjmp ---- */

static jmp_buf td_jump;

TD_NOINLINE void td_jump_out(void) {
    td_sink++;
    longjmp(td_jump, 1);
}

static int td_run_longjmp(void) {
    if (setjmp(td_jump) == 0) {
        td_jump_out();
        return 1; /* never reached */
    }
    return 3;
}

/* ---- riprel, tls ---- */

volatile uint64_t td_global = 0x1122334455667788ULL;
TD_THREAD_LOCAL volatile uint64_t td_local = 0x8877665544332211ULL;

TD_NOINLINE uint64_t td_riprel(void) {
    td_global ^= 0xFF;
    return td_global;
}

TD_NOINLINE uint64_t td_tls(void) {
    td_local ^= 0xFF;
    return td_local;
}

/* ---- rep ---- */

static unsigned char td_source[4096];
static unsigned char td_target[4096];

#if defined(_MSC_VER)
/* MSVC has no inline assembly on x64 and no intrinsic for repe cmpsb. */
#pragma section(".text")
__declspec(allocate(".text")) const unsigned char td_rep_movsb[] = {
    0x57,             /* push rdi        */
    0x56,             /* push rsi        */
    0x48, 0x89, 0xCF, /* mov  rdi, rcx   */
    0x48, 0x89, 0xD6, /* mov  rsi, rdx   */
    0x4C, 0x89, 0xC1, /* mov  rcx, r8    */
    0xF3, 0xA4,       /* rep  movsb      */
    0x5E,             /* pop  rsi        */
    0x5F,             /* pop  rdi        */
    0xC3,             /* ret             */
};
__declspec(allocate(".text")) const unsigned char td_repe_cmpsb[] = {
    0x57,             /* push rdi        */
    0x56,             /* push rsi        */
    0x48, 0x89, 0xCF, /* mov  rdi, rcx   */
    0x48, 0x89, 0xD6, /* mov  rsi, rdx   */
    0x4C, 0x89, 0xC1, /* mov  rcx, r8    */
    0x48, 0x39, 0xC0, /* cmp  rax, rax   */
    0xF3, 0xA6,       /* repe cmpsb      */
    0x48, 0x89, 0xC8, /* mov  rax, rcx   */
    0x5E,             /* pop  rsi        */
    0x5F,             /* pop  rdi        */
    0xC3,             /* ret             */
};
#define TD_COPY(to, from, n) ((void (*)(void*, const void*, size_t))(void*)td_rep_movsb)(to, from, n)
#define TD_COMPARE(a, b, n) \
    ((size_t(*)(const void*, const void*, size_t))(void*)td_repe_cmpsb)(a, b, n)
#else
TD_NOINLINE void td_rep_movsb(void* to, const void* from, size_t count) {
    __asm__ volatile("rep movsb" : "+D"(to), "+S"(from), "+c"(count) : : "memory");
}
/* Returns how many bytes were left when the comparison stopped. */
TD_NOINLINE size_t td_repe_cmpsb(const void* a, const void* b, size_t count) {
    __asm__ volatile("cmp %%rax, %%rax\n\trepe cmpsb"
                     : "+D"(a), "+S"(b), "+c"(count)
                     :
                     : "memory", "cc");
    return count;
}
#define TD_COPY(to, from, n) td_rep_movsb(to, from, n)
#define TD_COMPARE(a, b, n) td_repe_cmpsb(a, b, n)
#endif

static int td_run_rep(void) {
    size_t i;
    for (i = 0; i < sizeof(td_source); ++i) {
        td_source[i] = (unsigned char)(i * 7);
    }
    TD_COPY(td_target, td_source, sizeof(td_source));
    if (memcmp(td_target, td_source, sizeof(td_source)) != 0) {
        return 1;
    }
    td_target[99] ^= 1; /* the 100th comparison is the last one */
    return TD_COMPARE(td_target, td_source, sizeof(td_source)) == sizeof(td_source) - 100 ? 0 : 1;
}

/* ---- flags ---- */

TD_NOINLINE uint64_t td_flags(void) {
    td_sink++;
    return __readeflags();
}

/* ---- syscall ---- */

TD_NOINLINE void td_syscall(void) {
    int i;
    for (i = 0; i < 3; ++i) {
#if defined(_WIN32)
        SwitchToThread();
#else
        sched_yield();
#endif
    }
    td_sink++;
}

/* ---- crash, caught, spin, block ---- */

TD_NOINLINE void td_crash(void) {
    volatile int* volatile bad = (volatile int*)(uintptr_t)8;
    *bad = 1;
}

#if defined(_WIN32)
static LONG CALLBACK td_handler(EXCEPTION_POINTERS* info) {
    if (info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        ExitProcess(5);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static void td_install_handler(void) { AddVectoredExceptionHandler(1, td_handler); }
#else
static void td_handler(int signal_number) {
    (void)signal_number;
    _exit(5);
}
static void td_install_handler(void) { signal(SIGSEGV, td_handler); }
#endif

TD_NOINLINE void td_spin(void) {
    for (;;) {
        td_sink++;
    }
}

#if defined(_WIN32)
static DWORD WINAPI td_sleeper(LPVOID argument) {
    (void)argument;
    Sleep(INFINITE);
    return 0;
}
TD_NOINLINE void td_block(void) {
    WaitForSingleObject(CreateThread(NULL, 0, td_sleeper, NULL, 0, NULL), INFINITE);
}
#else
static pthread_mutex_t td_never = PTHREAD_MUTEX_INITIALIZER;
static void* td_sleeper(void* argument) {
    pthread_mutex_lock(&td_never);
    return argument;
}
TD_NOINLINE void td_block(void) {
    pthread_t thread;
    pthread_mutex_lock(&td_never);
    if (pthread_create(&thread, NULL, td_sleeper, NULL) == 0) {
        pthread_join(thread, NULL);
    }
}
#endif

/* ---- library, inside ---- */

TD_NOINLINE int td_library(void) {
    /* Not printf: with MSVC that is a wrapper inside the program. */
    static const char* const lines[3] = {"one", "two", "three"};
    int i;
    int written = 0;
    for (i = 0; i < 3; ++i) {
        written += puts(lines[i]) >= 0 ? 1 : 0;
    }
    return written;
}

TD_NOINLINE void td_crash_inside(void) {
    const char* volatile bad = (const char*)(uintptr_t)8;
    puts(bad);
    td_sink++;
}

/* ---- what a debugger looks for ---- */

struct td_table {
    char magic[16];
    const volatile void* address[18];
};

/* Not const: the loader fills in the addresses of a relocated program. */
struct td_table td_edge_table = {
    "td_edge_table_2",
    {
        (const volatile void*)td_exit_inside,
        (const volatile void*)td_before_sort,
        (const volatile void*)td_after_sort,
        (const volatile void*)td_shared,
        (const volatile void*)td_jump_out,
        (const volatile void*)td_riprel,
        (const volatile void*)td_tls,
        (const volatile void*)td_rep_movsb,
        (const volatile void*)td_repe_cmpsb,
        (const volatile void*)td_crash,
        (const volatile void*)td_spin,
        (const volatile void*)td_block,
        (const volatile void*)&td_shared_calls,
        (const volatile void*)&td_global,
        (const volatile void*)td_flags,
        (const volatile void*)td_syscall,
        (const volatile void*)td_library,
        (const volatile void*)td_crash_inside,
    },
};

int main(int argc, char** argv) {
    const char* scenario = argc > 1 ? argv[1] : "";
    if (td_edge_table.magic[0] != 't') {
        return 2;
    }
    if (strcmp(scenario, "exit") == 0) {
        td_exit_inside(7);
        return 1;
    }
    if (strcmp(scenario, "recurse") == 0) {
        int values[4] = {4, 2, 3, 1};
        td_sort(values, 4);
        return values[0] == 1 && values[3] == 4 ? 0 : 1;
    }
    if (strcmp(scenario, "threads") == 0) {
        return td_run_threads();
    }
    if (strcmp(scenario, "longjmp") == 0) {
        return td_run_longjmp();
    }
    if (strcmp(scenario, "riprel") == 0) {
        return td_riprel() == (0x1122334455667788ULL ^ 0xFF) ? 0 : 1;
    }
    if (strcmp(scenario, "tls") == 0) {
        return td_tls() == (0x8877665544332211ULL ^ 0xFF) ? 0 : 1;
    }
    if (strcmp(scenario, "rep") == 0) {
        return td_run_rep();
    }
    if (strcmp(scenario, "crash") == 0) {
        td_crash();
        return 1;
    }
    if (strcmp(scenario, "caught") == 0) {
        td_install_handler();
        td_crash();
        return 1;
    }
    if (strcmp(scenario, "flags") == 0) {
        return (td_flags() & 0x100) == 0 ? 0 : 1;
    }
    if (strcmp(scenario, "syscall") == 0) {
        td_syscall();
        return 0;
    }
    if (strcmp(scenario, "spin") == 0) {
        td_spin();
        return 1;
    }
    if (strcmp(scenario, "block") == 0) {
        td_block();
        return 1;
    }
    if (strcmp(scenario, "library") == 0) {
        return td_library() == 3 ? 0 : 1;
    }
    if (strcmp(scenario, "inside") == 0) {
        td_crash_inside();
        return 1;
    }
    printf("usage: target_edge exit|recurse|threads|longjmp|riprel|tls|rep|"
           "crash|caught|flags|syscall|spin|block|library|inside\n");
    return 2;
}
