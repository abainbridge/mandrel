#include "regex.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned allocation_attempts;
static unsigned fail_at;
static unsigned live_allocations;

void *__real_malloc(size_t size);
void *__real_calloc(size_t count, size_t size);
char *__real_strdup(const char *text);
void __real_free(void *pointer);

void *__wrap_malloc(size_t size) {
    if (++allocation_attempts == fail_at) return NULL;
    void *pointer = __real_malloc(size);
    if (pointer) ++live_allocations;
    return pointer;
}

void *__wrap_calloc(size_t count, size_t size) {
    if (++allocation_attempts == fail_at) return NULL;
    void *pointer = __real_calloc(count, size);
    if (pointer) ++live_allocations;
    return pointer;
}

char *__wrap_strdup(const char *text) {
    if (++allocation_attempts == fail_at) return NULL;
    char *copy = __real_strdup(text);
    if (copy) ++live_allocations;
    return copy;
}

void __wrap_free(void *pointer) {
    if (pointer) --live_allocations;
    __real_free(pointer);
}

int main(int argc, char **argv) {
    if (argc != 5) return 2;
    fail_at = (unsigned)strtoul(argv[1], NULL, 10);

    CompiledRegex *regex = regex_compile(argv[2]);
    int valid = 0;
    if (regex) {
        int match = regex_search(regex, argv[3], (unsigned)strlen(argv[3]));
        int miss = regex_search(regex, argv[4], (unsigned)strlen(argv[4]));
        valid = match == 1 && miss == 0;
        regex_free(regex);
    } else {
        valid = fail_at != 0 && regex_get_error()[0] != '\0';
    }
    printf("%u %u %d\n", allocation_attempts, live_allocations, valid);
    return 0;
}
