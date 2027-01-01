#include "regex.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static CompiledRegex *compile(const char *pattern) {
    CompiledRegex *regex = regex_compile(pattern);
    if (!regex) {
        fprintf(stderr, "Compilation failed: %s\n", regex_get_error());
        exit(EXIT_FAILURE);
    }
    return regex;
}

static void expect_status(int actual, int expected) {
    if (actual != expected) {
        fprintf(stderr, "Expected search status %d, got %d: %s\n",
                expected, actual, regex_get_error());
        exit(EXIT_FAILURE);
    }
}

static void expect_captures(int count, const RegexCaptureGroup *expected) {
    assert(g_regexNumCaptureGroups == count);
    for (int i = 0; i < count; ++i) {
        RegexCaptureGroup actual = g_regexCaptureGroups[i];
        assert(actual.start.line == expected[i].start.line);
        assert(actual.start.column == expected[i].start.column);
        assert(actual.end.line == expected[i].end.line);
        assert(actual.end.column == expected[i].end.column);
    }
}

static void expect_match(const char *pattern, const char *text, int count,
                         const RegexCaptureGroup *expected) {
    CompiledRegex *regex = compile(pattern);
    expect_status(regex_search(regex, text, (unsigned)strlen(text)), 1);
    expect_captures(count, expected);
    regex_free(regex);
}

static void test_grouped_alternation(void) {
    const RegexCaptureGroup captures[] = {{{1, 1}, {1, 4}}, {{1, 1}, {1, 3}}};
    expect_match("(a|ab)c", "abc", 2, captures);
}

static void test_quantifier_backtracks_against_entire_suffix(void) {
    const RegexCaptureGroup captures[] = {{{1, 1}, {1, 5}}};
    expect_match("a*aab", "aaab", 1, captures);
}

static void test_repeat_past_127_characters(void) {
    char text[130];
    memset(text, 'a', 128);
    text[128] = '\0';
    const RegexCaptureGroup captures[] = {{{1, 1}, {1, 129}}};
    expect_match("a+", text, 1, captures);
}

static void test_long_repeat_keeps_leftmost_start(void) {
    char text[130];
    memset(text, 'a', 128);
    memcpy(text + 128, "b", 2);
    const RegexCaptureGroup captures[] = {{{1, 1}, {1, 130}}};
    expect_match("a+b", text, 1, captures);
}

static void test_repeated_capture(void) {
    const RegexCaptureGroup captures[] = {{{1, 1}, {1, 3}}, {{1, 2}, {1, 3}}};
    expect_match("(a)+", "aa", 2, captures);
}

static void test_invalid_patterns(void) {
    assert(regex_compile("a)junk") == NULL);
    assert(regex_get_error()[0]);
    assert(regex_compile("*a") == NULL);
    assert(regex_get_error()[0]);
}

static void test_quantifier_depth_error(void) {
    char text[253], pattern[256];
    memset(text, 'a', sizeof(text) - 1);
    text[sizeof(text) - 1] = '\0';
    snprintf(pattern, sizeof(pattern), "(%s)+", text);
    CompiledRegex *regex = compile(pattern);
    int result = regex_search(regex, text, sizeof(text) - 1);
    if (result == 1) {
        const RegexCaptureGroup captures[] = {{{1, 1}, {1, 253}}, {{1, 1}, {1, 253}}};
        expect_captures(2, captures);
    } else {
        assert(result < 0);
        assert(regex_get_error()[0]);
    }
    regex_free(regex);
}

static void test_lone_carriage_return(void) {
    CompiledRegex *regex = compile("b");
    expect_status(regex_search(regex, "a\rb", 3), 1);
    regex_free(regex);
}

static void test_empty_repeat(void) {
    const RegexCaptureGroup captures[] = {{{1, 1}, {1, 2}}, {{1, 1}, {1, 1}}};
    expect_match("(a?)+b", "b", 2, captures);
}

typedef struct {
    CompiledRegex *inner;
    unsigned inner_searches;
} NestedSearch;

static const char *get_nested_line(unsigned line, unsigned *length, void *data) {
    NestedSearch *search = data;
    if (line == 1) {
        *length = 2;
        return "ab";
    }
    if (line == 2) {
        ++search->inner_searches;
        expect_status(regex_search(search->inner, "xx", 2), 1);
        *length = 1;
        return "c";
    }
    return NULL;
}

static void test_nested_callback_search(void) {
    CompiledRegex *outer = compile("(a|ab)\\nc");
    NestedSearch search = {.inner = compile("(x)+")};
    expect_status(regex_search_with_callback(outer, get_nested_line, &search), 1);
    assert(search.inner_searches == 1);
    const RegexCaptureGroup captures[] = {{{1, 1}, {2, 2}}, {{1, 1}, {1, 3}}};
    expect_captures(2, captures);
    regex_free(search.inner);
    regex_free(outer);
}

static void test_crlf(void) {
    const RegexCaptureGroup captures[] = {{{1, 1}, {2, 2}}};
    expect_match("a\\nb", "a\r\nb", 1, captures);
}

static double cpu_time_per_call(void (*work)(void *), void *data) {
    clock_t start = clock();
    assert(start != (clock_t)-1);
    double elapsed;
    unsigned calls = 0;
    do {
        work(data);
        ++calls;
        clock_t end = clock();
        assert(end != (clock_t)-1);
        elapsed = (double)(end - start) / CLOCKS_PER_SEC;
    } while (elapsed < 0.03);
    return elapsed / calls;
}

static void expect_linear_scaling(void (*work)(void *), void *small, void *large,
                                  unsigned searched_bytes) {
    double small_time = cpu_time_per_call(work, small);
    double large_time = cpu_time_per_call(work, large);
    for (int i = 1; i < 3; ++i) {
        double sample = cpu_time_per_call(work, small);
        if (sample < small_time) small_time = sample;
        sample = cpu_time_per_call(work, large);
        if (sample < large_time) large_time = sample;
    }

    // Four times the input should take about 4x the time for linear work
    // and about 16x for quadratic work. Leave room for measurement noise.
    double ratio = large_time / small_time;
    if (searched_bytes) {
        printf("  %.2f MB/s (%u bytes, CPU time)\n", searched_bytes / (1e6 * large_time),
               searched_bytes);
    }
    printf("  %.2fx CPU time for about 4x the input\n", ratio);
    if (ratio >= 9) {
        fprintf(stderr, "Expected CPU time ratio below 9x, got %.2fx\n", ratio);
        exit(EXIT_FAILURE);
    }
}

static char *repeat_with_suffix(const char *unit, unsigned count, const char *suffix) {
    size_t unit_len = strlen(unit);
    char *text = malloc(unit_len * count + strlen(suffix) + 1);
    assert(text);
    char *next = text;
    for (unsigned i = 0; i < count; ++i) {
        memcpy(next, unit, unit_len);
        next += unit_len;
    }
    strcpy(next, suffix);
    return text;
}

typedef struct {
    const char *bytes;
    unsigned length;
} Text;

typedef struct {
    CompiledRegex *regex;
    Text text;
    int expected;
} FlatSearch;

static void flat_search(void *data) {
    FlatSearch *search = data;
    expect_status(regex_search(search->regex, search->text.bytes, search->text.length),
                  search->expected);
}

static void expect_flat_search_scales(const char *pattern, Text small, Text large, int expected) {
    CompiledRegex *regex = compile(pattern);
    FlatSearch small_search = {regex, small, expected};
    FlatSearch large_search = {regex, large, expected};
    expect_linear_scaling(flat_search, &small_search, &large_search, large.length);
    regex_free(regex);
}

static void test_backtracking_scales_with_repeat_length(void) {
    // The first branch tries every repetition count before the second branch matches.
    char *small = repeat_with_suffix("a", 64, "c");
    char *large = repeat_with_suffix("a", 256, "c");
    expect_flat_search_scales("(a*b|a+)c", (Text){small, 65}, (Text){large, 257}, 1);
    free(large);
    free(small);
}

static char *load_sherlock(unsigned *length) {
    const char *path = "tests/sherlock.txt";
    FILE *file = fopen(path, "rb");
    if (!file) {
        perror(path);
        exit(EXIT_FAILURE);
    }
    long size = -1;
    if (fseek(file, 0, SEEK_END) == 0) size = ftell(file);
    if (size < 4 || (unsigned long)size >= UINT_MAX || fseek(file, 0, SEEK_SET) != 0) {
        fprintf(stderr, "Cannot determine a supported input size for %s\n", path);
        exit(EXIT_FAILURE);
    }
    *length = (unsigned)size;
    char *bytes = malloc(*length);
    assert(bytes);
    if (fread(bytes, 1, *length, file) != *length) {
        fprintf(stderr, "Cannot read all of %s\n", path);
        exit(EXIT_FAILURE);
    }
    fclose(file);
    if (memchr(bytes, '\001', *length)) {
        fprintf(stderr, "%s contains the byte reserved for benchmark patterns\n", path);
        exit(EXIT_FAILURE);
    }
    return bytes;
}

static char *make_single_line(Text input) {
    // Preserve the byte count while turning line breaks into spaces.
    char *bytes = malloc(input.length + 1);
    assert(bytes);
    for (unsigned i = 0; i < input.length; ++i) {
        char c = input.bytes[i];
        bytes[i] = (c == '\r' || c == '\n') ? ' ' : c;
    }
    // The reserved byte forces the match to occur at the end.
    bytes[input.length] = '\001';
    return bytes;
}

static Text *index_lines(Text input, unsigned *line_count) {
    *line_count = 1;
    for (unsigned i = 0; i < input.length; ++i) {
        if (input.bytes[i] == '\n') ++*line_count;
    }
    Text *lines = calloc(*line_count, sizeof(*lines));
    assert(lines);
    unsigned start = 0;
    unsigned line = 0;
    for (unsigned end = 0; end < input.length; ++end) {
        if (input.bytes[end] != '\n') continue;
        unsigned length = end - start;
        if (length && input.bytes[end - 1] == '\r') --length;
        lines[line++] = (Text){input.bytes + start, length};
        start = end + 1;
    }
    lines[line] = (Text){input.bytes + start, input.length - start};
    return lines;
}

typedef struct {
    CompiledRegex *regex;
    const Text *lines;
    const char *end;
    unsigned line_count;
    unsigned first_line;
    unsigned first_offset;
    unsigned requests;
    unsigned matches;
    int use_callback;
} CorpusSearch;

static const char *get_performance_line(unsigned line, unsigned *length, void *data) {
    CorpusSearch *search = data;
    ++search->requests;
    if (line > search->line_count - search->first_line) return NULL;
    Text text = search->lines[search->first_line + line - 1];
    unsigned offset = line == 1 ? search->first_offset : 0;
    *length = text.length - offset;
    return text.bytes + offset;
}

static void test_literal_prefix_skips_failed_candidates(void) {
    const char bytes[] = "immX\r\nimimmense\r\n";
    const RegexCaptureGroup captures[] = {{{2, 3}, {2, 10}}};
    expect_match("imm.*nse", bytes, 1, captures);

    unsigned line_count;
    Text *lines = index_lines((Text){bytes, sizeof(bytes) - 1}, &line_count);
    CorpusSearch search = {
        .regex = compile("imm.*nse"), .lines = lines, .line_count = line_count
    };
    expect_status(regex_search_with_callback(search.regex, get_performance_line, &search), 1);
    expect_captures(1, captures);
    regex_free(search.regex);
    free(lines);
}

static void search_all_matches(void *data) {
    CorpusSearch *search = data;
    search->first_line = 0;
    search->first_offset = 0;
    search->requests = 0;
    search->matches = 0;

    for (;;) {
        int result;
        if (search->use_callback) {
            result = regex_search_with_callback(search->regex, get_performance_line, search);
        } else {
            const char *start = search->lines[search->first_line].bytes + search->first_offset;
            result = regex_search(search->regex, start, (unsigned)(search->end - start));
        }
        if (result != 1) {
            expect_status(result, 0);
            break;
        }

        // Capture locations are relative to the current search. Resume at
        // the exclusive end so later matches on this line are still eligible.
        RegexLocation end = g_regexCaptureGroups[0].end;
        assert(end.line >= 1 && end.line <= search->line_count - search->first_line);
        assert(end.column >= 1 && (end.line > 1 || end.column > 1));
        if (end.line > 1) search->first_offset = 0;
        search->first_line += end.line - 1;
        search->first_offset += end.column - 1;
        assert(search->first_offset <= search->lines[search->first_line].length);
        ++search->matches;
    }

    if (search->use_callback) {
        // A successful search can read ahead to the next line. On restart,
        // both that line and the line containing the match can be requested again.
        assert(search->requests <= search->line_count + 2 * search->matches + 1);
    }
}

static void test_sherlock_match_counts(Text corpus) {
    unsigned line_count;
    Text *lines = index_lines(corpus, &line_count);
    assert(line_count >= 4);
    CompiledRegex *regex = compile("imm.*nse");
    Text last_quarter_line = lines[line_count / 4 - 1];
    CorpusSearch small = {
        .regex = regex, .lines = lines, .line_count = line_count / 4,
        .end = last_quarter_line.bytes + last_quarter_line.length
    };
    CorpusSearch large = {
        .regex = regex, .lines = lines, .line_count = line_count,
        .end = corpus.bytes + corpus.length
    };

    puts("  Flat multiline search, imm.*nse");
    expect_linear_scaling(search_all_matches, &small, &large, corpus.length);
    printf("  %u matches\n", large.matches);
    unsigned small_matches = small.matches;
    unsigned large_matches = large.matches;

    puts("  Callback search, imm.*nse");
    small.use_callback = large.use_callback = 1;
    expect_linear_scaling(search_all_matches, &small, &large, corpus.length);
    printf("  %u matches\n", large.matches);
    assert(small.matches == small_matches && large.matches == large_matches);
    regex_free(regex);
    free(lines);
}

static void test_sherlock_throughput(void) {
    unsigned length;
    char *bytes = load_sherlock(&length);
    Text corpus = {bytes, length};
    Text quarter = {bytes, length / 4};

    test_sherlock_match_counts(corpus);

    puts("  Single-line search, match at the end");
    char *small_line = make_single_line(quarter);
    char *large_line = make_single_line(corpus);
    expect_flat_search_scales("\001", (Text){small_line, quarter.length + 1},
                              (Text){large_line, corpus.length + 1}, 1);
    free(large_line);
    free(small_line);

    puts("  Flat search with quantifier backtracking, no match");
    expect_flat_search_scales("[A-Za-z]+\001", quarter, corpus, 0);

    free(bytes);
}

static void compile_and_free(void *pattern) {
    regex_free(compile(pattern));
}

static void test_compile_scales_with_alternation_count(void) {
    char *small = repeat_with_suffix("[ab]c?|", 2048, "z");
    char *large = repeat_with_suffix("[ab]c?|", 8192, "z");
    expect_linear_scaling(compile_and_free, small, large, 0);
    free(large);
    free(small);
}

static void run_test(const char *name, void (*test)(void)) {
    puts(name);
    fflush(stdout);
    test();
}

#define RUN(test) run_test(#test, test)

int main(void) {
    RUN(test_grouped_alternation);
    RUN(test_quantifier_backtracks_against_entire_suffix);
    RUN(test_repeat_past_127_characters);
    RUN(test_long_repeat_keeps_leftmost_start);
    RUN(test_repeated_capture);
    RUN(test_invalid_patterns);
    RUN(test_quantifier_depth_error);
    RUN(test_lone_carriage_return);
    RUN(test_empty_repeat);
    RUN(test_nested_callback_search);
    RUN(test_crlf);
    RUN(test_literal_prefix_skips_failed_candidates);
    RUN(test_backtracking_scales_with_repeat_length);
    RUN(test_sherlock_throughput);
    RUN(test_compile_scales_with_alternation_count);
    return EXIT_SUCCESS;
}
