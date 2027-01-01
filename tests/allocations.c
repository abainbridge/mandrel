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

static unsigned check_compile(const char *pattern, const char *match, const char *miss,
                              unsigned failing_allocation) {
    fail_at = failing_allocation;
    allocation_attempts = 0;

    CompiledRegex *regex = regex_compile(pattern);
    int valid;
    if (regex) {
        int match_status = regex_search(regex, match, (unsigned)strlen(match));
        int miss_status = regex_search(regex, miss, (unsigned)strlen(miss));
        valid = match_status == 1 && miss_status == 0;
        regex_free(regex);
    } else {
        valid = fail_at != 0 && regex_get_error()[0] != '\0';
    }
    if (!valid || live_allocations) {
        fprintf(stderr, "Pattern \"%s\", failing allocation %u: %s; %u live allocations\n",
                pattern, fail_at, valid ? "valid result" : "invalid result", live_allocations);
        exit(EXIT_FAILURE);
    }
    return allocation_attempts;
}

int main(void) {
    puts("test_compile_free_releases_every_allocation");
    fflush(stdout);
    check_compile("abc", "abc", "c", 0);

    puts("test_allocation_failure_preserves_compile_contract");
    fflush(stdout);
    const struct {
        const char *pattern;
        const char *match;
        const char *miss;
    } cases[] = {
        {"(a)", "a", "b"},
        {"abc", "abc", "c"},
        {"a|b", "b", "c"},
        {"a+", "aaa", "b"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const char *pattern = cases[i].pattern;
        const char *match = cases[i].match;
        const char *miss = cases[i].miss;
        unsigned attempts = check_compile(pattern, match, miss, 0);
        for (unsigned n = 1; n <= attempts; ++n) {
            check_compile(pattern, match, miss, n);
        }
    }
    return EXIT_SUCCESS;
}
