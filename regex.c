// This code was written by Gemini, with the following prompt:

// I want C code for a regex library. I only want it to work on latin-1 text. I want the expression syntax to be PCRE compatible. 
// 
// The data provided by the callback is guaranteed to remain valid through the entire matching session. So the library only needs 
// to store the pointers and lengths of blocks provided by the callback. I'd suggest implementing a sliding window of 128 such blocks.
// 
// I want to be able to use parentheses to grab matching sections, like with PCRE, aka capture groups.
//
// I want *, +, ?, character classes [...], alternation (ie |), escape sequences (including \d, \w, \s, \D, \W, \S.
//
// I don't need {n,m}, look arounds, named capture groups, back references.
//
// Use a simple recursive-descent backtracking engine.
//
// I don't need thread safety.
//
// Don't allocate any memory dynamically.
//
// I need to be able to compile multiple expressions and store the result. Allocate storage in regex_compile() using the heap and 
// return a pointer for the caller to store.
// regex_free() deallocates a compiled expression.
//
// In the matching phase, store the call stack in a static fixed size buffer (maybe 16 KB). If the stack overflows, return an error.
//
// Use a single internal static buffer of 128 characters to store the error message.
//
// Here is the header file containing the public interface:

#include "regex.h"
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

RegexCaptureGroup g_regexCaptureGroups[8];
int g_regexNumCaptureGroups;

static char s_error_buf[128];

static void set_error(const char *message) {
    snprintf(s_error_buf, sizeof(s_error_buf), "%s", message);
}

char const *regex_get_error(void) {
    return s_error_buf;
}

#define WINDOW_SIZE 128

typedef struct {
    unsigned line;
    unsigned length;
    const char *data;
} WindowBlock;

typedef struct {
    RegexGetLineCallback callback;
    void *user_data;
    const char *haystack;
    unsigned haystack_len;
    WindowBlock window[WINDOW_SIZE];
} TextReader;

typedef struct {
    RegexLocation location;
    unsigned offset;
} TextPosition;

static const WindowBlock *get_line(TextReader *reader, unsigned line) {
    WindowBlock *block = &reader->window[line % WINDOW_SIZE];
    if (block->line != line) {
        block->line = line;
        block->length = 0;
        block->data = reader->callback(line, &block->length, reader->user_data);
    }
    return block;
}

static int text_get_char(TextReader *reader, TextPosition pos) {
    if (reader->callback) {
        const WindowBlock *line = get_line(reader, pos.location.line);
        if (!line->data) return -1;
        if (pos.location.column <= line->length) {
            return (unsigned char)line->data[pos.location.column - 1];
        }
        if (pos.location.line < UINT_MAX && get_line(reader, pos.location.line + 1)->data) {
            return '\n';
        }
        return -1;
    }

    if (pos.offset == reader->haystack_len) return -1;
    int c = (unsigned char)reader->haystack[pos.offset];
    if (c == '\r' && pos.offset + 1 < reader->haystack_len &&
        reader->haystack[pos.offset + 1] == '\n') {
        return '\n';
    }
    return c;
}

static void text_advance(TextReader *reader, TextPosition *pos, int c) {
    if (!reader->callback) {
        // The reader presents CRLF as one newline.
        if (c == '\n' && reader->haystack[pos->offset] == '\r') ++pos->offset;
        ++pos->offset;
    }
    if (c == '\n') {
        ++pos->location.line;
        pos->location.column = 1;
    } else {
        ++pos->location.column;
    }
}

// The parser emits a graph of instructions. Each fragment has one exit
// whose successor is filled in by the enclosing expression.
typedef enum {
    OP_LITERAL,
    OP_ANY,
    OP_CLASS,
    OP_JUMP,
    OP_SPLIT,
    OP_REPEAT,
    OP_REPEAT_END,
    OP_CAPTURE_START,
    OP_CAPTURE_END,
    OP_MATCH
} OpCode;

#define NO_TARGET SIZE_MAX

typedef struct {
    OpCode op;
    size_t next;
    size_t alternate;
    unsigned char value;
    unsigned char class_bits[32];
} Instruction;

struct CompiledRegex {
    size_t entry;
    int num_capture_groups;
    unsigned prefix_length;
    unsigned char prefix[8];
    Instruction code[];
};

typedef struct {
    const unsigned char *cursor;
    Instruction *code;
    size_t count;
    int groups;
} Parser;

typedef struct {
    size_t start;
    size_t end;
} Fragment;

static const Fragment INVALID_FRAGMENT = {NO_TARGET, NO_TARGET};

static size_t emit(Parser *parser, OpCode op) {
    size_t index = parser->count++;
    parser->code[index] = (Instruction){
        .op = op, .next = NO_TARGET, .alternate = NO_TARGET
    };
    return index;
}

static Fragment one_instruction(size_t index) {
    return (Fragment){index, index};
}

static void set_bit(unsigned char *bits, unsigned c) {
    bits[c >> 3] |= 1u << (c & 7);
}

static int test_bit(const unsigned char *bits, unsigned c) {
    return (bits[c >> 3] & (1u << (c & 7))) != 0;
}

static void add_range(unsigned char *bits, unsigned first, unsigned last) {
    for (unsigned c = first; c <= last; ++c) set_bit(bits, c);
}

static int add_escape_class(unsigned char *bits, unsigned char escape) {
    unsigned char members[32] = {0};
    switch (escape) {
    case 'd':
    case 'D':
        add_range(members, '0', '9');
        break;
    case 'w':
    case 'W':
        add_range(members, '0', '9');
        add_range(members, 'A', 'Z');
        add_range(members, 'a', 'z');
        set_bit(members, '_');
        break;
    case 's':
    case 'S':
        set_bit(members, ' ');
        set_bit(members, '\t');
        set_bit(members, '\n');
        set_bit(members, '\r');
        set_bit(members, '\f');
        set_bit(members, '\v');
        break;
    default:
        return 0;
    }

    int negate = escape == 'D' || escape == 'W' || escape == 'S';
    for (size_t i = 0; i < sizeof(members); ++i) {
        bits[i] |= negate ? (unsigned char)~members[i] : members[i];
    }
    return 1;
}

static unsigned char escaped_literal(unsigned char escape) {
    switch (escape) {
    case 'a': return '\a';
    case 'e': return 27;
    case 'f': return '\f';
    case 'n': return '\n';
    case 'r': return '\r';
    case 't': return '\t';
    case 'v': return '\v';
    default: return escape;
    }
}

static Fragment parse_alt(Parser *parser);

static Fragment parse_class(Parser *parser) {
    size_t index = emit(parser, OP_CLASS);
    Instruction *instruction = &parser->code[index];
    if (*parser->cursor == '^') {
        instruction->value = 1;
        ++parser->cursor;
    }

    // A closing bracket in the first position is a literal.
    if (*parser->cursor == ']') {
        set_bit(instruction->class_bits, *parser->cursor++);
    }

    while (*parser->cursor && *parser->cursor != ']') {
        unsigned char first = *parser->cursor++;
        if (first == '\\') {
            if (!*parser->cursor) break;
            first = *parser->cursor++;
            if (add_escape_class(instruction->class_bits, first)) continue;
            first = escaped_literal(first);
        }

        unsigned char last = first;
        if (parser->cursor[0] == '-' && parser->cursor[1] && parser->cursor[1] != ']') {
            ++parser->cursor;
            last = *parser->cursor++;
            if (last == '\\') {
                if (!*parser->cursor) break;
                last = *parser->cursor++;
                if (last && strchr("dDwWsS", last)) {
                    set_error("Character class escape cannot end a range.");
                    return INVALID_FRAGMENT;
                }
                last = escaped_literal(last);
            }
            if (last < first) {
                set_error("Character class range is out of order.");
                return INVALID_FRAGMENT;
            }
        }
        add_range(instruction->class_bits, first, last);
    }

    if (*parser->cursor != ']') {
        set_error("Unterminated character class.");
        return INVALID_FRAGMENT;
    }
    ++parser->cursor;
    return one_instruction(index);
}

static Fragment parse_atom(Parser *parser) {
    unsigned char c = *parser->cursor++;
    switch (c) {
    case '(': {
        if (parser->groups == 7) {
            set_error("Too many capture groups (max 7 allowed).");
            return INVALID_FRAGMENT;
        }
        unsigned char group = (unsigned char)++parser->groups;
        Fragment sub = parse_alt(parser);
        if (sub.start == NO_TARGET) return sub;
        if (*parser->cursor != ')') {
            set_error("Unmatched opening parenthesis.");
            return INVALID_FRAGMENT;
        }
        ++parser->cursor;

        size_t start = emit(parser, OP_CAPTURE_START);
        size_t end = emit(parser, OP_CAPTURE_END);
        parser->code[start].value = parser->code[end].value = group;
        parser->code[start].next = sub.start;
        parser->code[sub.end].next = end;
        return (Fragment){start, end};
    }
    case '.':
        return one_instruction(emit(parser, OP_ANY));
    case '[':
        return parse_class(parser);
    case '*':
    case '+':
    case '?':
        set_error("Quantifier has no preceding atom or follows another quantifier.");
        return INVALID_FRAGMENT;
    case '\\': {
        if (!*parser->cursor) {
            set_error("Trailing backslash.");
            return INVALID_FRAGMENT;
        }
        c = *parser->cursor++;
        size_t index = emit(parser, OP_CLASS);
        Instruction *instruction = &parser->code[index];
        if (!add_escape_class(instruction->class_bits, c)) {
            instruction->op = OP_LITERAL;
            instruction->value = escaped_literal(c);
        }
        return one_instruction(index);
    }
    default: {
        size_t index = emit(parser, OP_LITERAL);
        parser->code[index].value = c;
        return one_instruction(index);
    }
    }
}

static Fragment parse_quantified(Parser *parser) {
    Fragment atom = parse_atom(parser);
    if (atom.start == NO_TARGET) return atom;

    unsigned char quantifier = *parser->cursor;
    if (quantifier != '*' && quantifier != '+' && quantifier != '?') return atom;
    ++parser->cursor;

    size_t end = emit(parser, OP_JUMP);
    size_t choice = emit(parser, quantifier == '?' ? OP_SPLIT : OP_REPEAT);
    parser->code[choice].next = atom.start;
    parser->code[choice].alternate = end;

    if (quantifier == '?') {
        parser->code[atom.end].next = end;
        return (Fragment){choice, end};
    }

    size_t repeat_end = emit(parser, OP_REPEAT_END);
    parser->code[atom.end].next = repeat_end;
    parser->code[repeat_end].next = choice;
    parser->code[repeat_end].alternate = end;

    // For +, enter the same body once before offering the exit branch.
    size_t start = choice;
    if (quantifier == '+') {
        start = emit(parser, OP_REPEAT);
        parser->code[start].next = atom.start;
    }
    return (Fragment){start, end};
}

static Fragment parse_concat(Parser *parser) {
    if (!*parser->cursor || *parser->cursor == ')' || *parser->cursor == '|') {
        return one_instruction(emit(parser, OP_JUMP));
    }
    Fragment concat = parse_quantified(parser);
    while (concat.start != NO_TARGET && *parser->cursor &&
           *parser->cursor != ')' && *parser->cursor != '|') {
        Fragment right = parse_quantified(parser);
        if (right.start == NO_TARGET) return right;
        parser->code[concat.end].next = right.start;
        concat.end = right.end;
    }
    return concat;
}

static Fragment parse_alt(Parser *parser) {
    Fragment branch = parse_concat(parser);
    if (branch.start == NO_TARGET || *parser->cursor != '|') return branch;

    size_t end = emit(parser, OP_JUMP);
    size_t entry = emit(parser, OP_SPLIT);
    size_t choice = entry;
    for (;;) {
        parser->code[choice].next = branch.start;
        parser->code[branch.end].next = end;
        ++parser->cursor;
        branch = parse_concat(parser);
        if (branch.start == NO_TARGET) return branch;
        if (*parser->cursor != '|') break;

        size_t next_choice = emit(parser, OP_SPLIT);
        parser->code[choice].alternate = next_choice;
        choice = next_choice;
    }
    parser->code[choice].alternate = branch.start;
    parser->code[branch.end].next = end;
    return (Fragment){entry, end};
}

CompiledRegex *regex_compile(const char *pattern) {
    s_error_buf[0] = '\0';
    if (!pattern) {
        set_error("Null pattern provided.");
        return NULL;
    }

    // Start with room for an empty branch and OP_MATCH. Each byte can
    // emit one instruction, with extra space for branches and repetitions.
    size_t capacity = 2;
    size_t max_capacity = (SIZE_MAX - sizeof(CompiledRegex)) / sizeof(Instruction);
    for (const char *p = pattern; *p; ++p) {
        size_t count = 1;
        switch (*p) {
        case '(':
        case '?':
            count = 2;
            break;
        case '|':
        case '*':
            count = 3;
            break;
        case '+':
            count = 4;
            break;
        }
        if (count > max_capacity - capacity) {
            set_error("Pattern is too large.");
            return NULL;
        }
        capacity += count;
    }

    CompiledRegex *regex = malloc(sizeof(*regex) + capacity * sizeof(Instruction));
    if (!regex) {
        set_error("Memory allocation failed.");
        return NULL;
    }

    Parser parser = {.cursor = (const unsigned char *)pattern, .code = regex->code};
    Fragment root = parse_alt(&parser);
    if (root.start == NO_TARGET || *parser.cursor) {
        if (root.start != NO_TARGET) set_error("Unmatched closing parenthesis.");
        free(regex);
        return NULL;
    }
    regex->code[root.end].next = emit(&parser, OP_MATCH);
    regex->num_capture_groups = parser.groups;
    regex->entry = root.start;

    // Every candidate must pass these literal instructions before it can
    // branch or backtrack. Newlines are handled by the text reader.
    regex->prefix_length = 0;
    const Instruction *instruction = &regex->code[root.start];
    while (regex->prefix_length < sizeof(regex->prefix) && instruction->op == OP_LITERAL &&
           instruction->value != '\r' && instruction->value != '\n') {
        regex->prefix[regex->prefix_length++] = instruction->value;
        instruction = &regex->code[instruction->next];
    }
    return regex;
}

void regex_free(CompiledRegex *regex) {
    free(regex);
}

typedef enum {
    SAVE_CHOICE,
    SAVE_REPEAT,
    SAVE_CAPTURE_START,
    SAVE_CAPTURE_END
} StackEntryType;

typedef struct {
    size_t target;
    TextPosition pos;
    unsigned repeat;
    StackEntryType type;
} StackEntry;

#define NO_REPEAT UINT_MAX
#define STACK_CAPACITY ((16 * 1024) / sizeof(StackEntry))
static StackEntry s_stack[STACK_CAPACITY];
static unsigned s_stack_reserved;

static int push_entry(unsigned *used, StackEntry entry) {
    if (*used == STACK_CAPACITY) return 0;
    s_stack[(*used)++] = entry;
    return 1;
}

static int match_at(const CompiledRegex *regex, TextReader *reader, TextPosition pos,
                    RegexCaptureGroup *captures) {
    size_t pc = regex->entry;
    const unsigned base = s_stack_reserved;
    unsigned used = base;
    unsigned repeat = NO_REPEAT;

    for (;;) {
        const Instruction *instruction = &regex->code[pc];
        switch (instruction->op) {
        case OP_LITERAL:
        case OP_ANY:
        case OP_CLASS: {
            // A line callback can perform a nested search. Keep the frames
            // it needs above the frames that are still live in this match.
            s_stack_reserved = used;
            int c = text_get_char(reader, pos);
            s_stack_reserved = base;
            if (c < 0) goto backtrack;
            if (instruction->op == OP_LITERAL && c != instruction->value) goto backtrack;
            if (instruction->op == OP_ANY && c == '\n') goto backtrack;
            if (instruction->op == OP_CLASS &&
                test_bit(instruction->class_bits, (unsigned)c) == instruction->value) {
                goto backtrack;
            }
            text_advance(reader, &pos, c);
            break;
        }
        case OP_JUMP:
            break;
        case OP_SPLIT:
        case OP_REPEAT: {
            int is_repeat = instruction->op == OP_REPEAT;
            StackEntry entry = {
                .target = instruction->alternate, .pos = pos, .repeat = repeat,
                .type = is_repeat ? SAVE_REPEAT : SAVE_CHOICE
            };
            if (!push_entry(&used, entry)) return -2;
            if (is_repeat) repeat = used - 1;
            break;
        }
        case OP_REPEAT_END: {
            const StackEntry *start = &s_stack[repeat];
            repeat = start->repeat;
            if (pos.location.line == start->pos.location.line &&
                pos.location.column == start->pos.location.column) {
                // An empty iteration can succeed once. Skip the loop edge.
                pc = instruction->alternate;
                continue;
            }
            break;
        }
        case OP_CAPTURE_START:
        case OP_CAPTURE_END: {
            RegexCaptureGroup *group = &captures[instruction->value];
            int is_start = instruction->op == OP_CAPTURE_START;
            RegexLocation *location = is_start ? &group->start : &group->end;
            if (used > base) {
                StackEntry entry = {
                    .target = instruction->value, .pos = {.location = *location},
                    .type = is_start ? SAVE_CAPTURE_START : SAVE_CAPTURE_END
                };
                if (!push_entry(&used, entry)) return -2;
            }
            *location = pos.location;
            break;
        }
        case OP_MATCH:
            captures[0].end = pos.location;
            return 1;
        }
        pc = instruction->next;
        continue;

    backtrack:
        pc = NO_TARGET;
        while (used > base) {
            const StackEntry *entry = &s_stack[--used];
            if (entry->type == SAVE_CAPTURE_START) {
                captures[entry->target].start = entry->pos.location;
            } else if (entry->type == SAVE_CAPTURE_END) {
                captures[entry->target].end = entry->pos.location;
            } else if (entry->target != NO_TARGET) {
                pc = entry->target;
                pos = entry->pos;
                repeat = entry->repeat;
                break;
            }
        }
        if (pc == NO_TARGET) return 0;
    }
}

static void clear_captures(void) {
    g_regexNumCaptureGroups = 0;
    memset(g_regexCaptureGroups, 0, sizeof(g_regexCaptureGroups));
}

static const char *find_prefix(const CompiledRegex *regex, const char *text, size_t length) {
    size_t suffix_length = regex->prefix_length - 1;
    if (length <= suffix_length) return NULL;
    if (!suffix_length) return memchr(text, regex->prefix[0], length);

    const char *limit = text + length - suffix_length;
    while (text < limit) {
        const char *candidate = memchr(text, regex->prefix[0], (size_t)(limit - text));
        if (!candidate) return NULL;
        if (memcmp(candidate + 1, regex->prefix + 1, suffix_length) == 0) return candidate;
        text = candidate + 1;
    }
    return NULL;
}

static int find_start_candidate(const CompiledRegex *regex, TextReader *reader,
                                TextPosition *start) {
    if (reader->callback) {
        for (;;) {
            const WindowBlock *line = get_line(reader, start->location.line);
            if (!line->data) return 0;
            unsigned offset = start->location.column - 1;
            const char *candidate = find_prefix(regex, line->data + offset, line->length - offset);
            if (candidate) {
                start->location.column = (unsigned)(candidate - line->data) + 1;
                return 1;
            }

            if (start->location.line == UINT_MAX) return 0;
            ++start->location.line;
            start->location.column = 1;
        }
    }

    if (start->offset == reader->haystack_len) return 0;
    const char *text = reader->haystack + start->offset;
    const char *candidate = find_prefix(regex, text, reader->haystack_len - start->offset);
    if (!candidate) return 0;

    // Recover the public location by counting line breaks only after finding
    // a candidate. LF accounts for both LF and CRLF.
    while (text < candidate) {
        const char *newline = memchr(text, '\n', (size_t)(candidate - text));
        if (!newline) break;
        ++start->location.line;
        start->location.column = 1;
        text = newline + 1;
    }
    start->location.column += (unsigned)(candidate - text);
    start->offset = (unsigned)(candidate - reader->haystack);
    return 1;
}

static int execute_search(const CompiledRegex *regex, TextReader *reader) {
    TextPosition start = {.location = {1, 1}};
    for (;;) {
        if (regex->prefix_length && !find_start_candidate(regex, reader, &start)) break;
        RegexCaptureGroup captures[8] = {0};
        captures[0].start = start.location;
        int result = match_at(regex, reader, start, captures);
        if (result < 0) {
            clear_captures();
            set_error("Stack overflow during matching phase.");
            return result;
        }
        if (result > 0) {
            memcpy(g_regexCaptureGroups, captures, sizeof(captures));
            g_regexNumCaptureGroups = 1 + regex->num_capture_groups;
            return result;
        }

        int c = text_get_char(reader, start);
        if (c < 0) break;
        text_advance(reader, &start, c);
    }
    clear_captures();
    return 0;
}

static void reset_search_results(void) {
    s_error_buf[0] = '\0';
    clear_captures();
}

int regex_search(const CompiledRegex *regex, const char *haystack, unsigned haystack_len) {
    reset_search_results();
    if (!regex || (!haystack && haystack_len)) {
        set_error("Invalid arguments to regex_search.");
        return -1;
    }

    TextReader reader = {.haystack = haystack, .haystack_len = haystack_len};
    return execute_search(regex, &reader);
}

int regex_search_with_callback(const CompiledRegex *regex, RegexGetLineCallback callback,
                               void *user_data) {
    reset_search_results();
    if (!regex || !callback) {
        set_error("Null arguments passed to regex_search_with_callback.");
        return -1;
    }

    TextReader reader = {.callback = callback, .user_data = user_data};
    return execute_search(regex, &reader);
}
