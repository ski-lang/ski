#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static long long scalar_work(long long n) {
    long long sum = 0;
    long long acc = 1;
    long long i = 0;
    while (i < n) {
        sum += i;
        acc = ((acc * 3) + 7) % 1000003;
        i += 1;
    }
    return sum + acc;
}

static long long scan_tokens(long long n) {
    long long state = 0;
    long long hash = 5381;
    long long i = 0;
    while (i < n) {
        long long kind = i & 15;
        if (kind == 0) {
            state = 1;
        } else if (kind < 4) {
            state = ((state * 33) + kind) & 0xFFFF;
        } else if (kind < 8) {
            state = (state ^ (kind << 2)) & 0xFFFF;
        } else {
            state = (state + (kind >> 1) + 1) & 0xFFFF;
        }
        hash = ((hash * 33) ^ state) & 0x0FFFFFFF;
        i += 1;
    }
    return hash;
}

static long long elapsed_ns(struct timespec start, struct timespec end) {
    return (long long)(end.tv_sec - start.tv_sec) * 1000000000LL +
           (long long)(end.tv_nsec - start.tv_nsec);
}

int main(int argc, char **argv) {
    long long n = argc > 1 ? strtoll(argv[1], NULL, 10) : 2000000;
    if (n <= 0)
        n = 1;
    struct timespec start;
    struct timespec end;

    clock_gettime(CLOCK_MONOTONIC, &start);
    long long work = scalar_work(n);
    clock_gettime(CLOCK_MONOTONIC, &end);
    printf("scalar_loop_bench result=%lld ns=%lld\n", work,
           elapsed_ns(start, end));

    clock_gettime(CLOCK_MONOTONIC, &start);
    long long scan = scan_tokens(n);
    clock_gettime(CLOCK_MONOTONIC, &end);
    printf("compiler_state_bench result=%lld ns=%lld\n", scan,
           elapsed_ns(start, end));
    return 0;
}
