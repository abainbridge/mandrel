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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>

// Globals required by public interface
RegexCaptureGroup g_regexCaptureGroups[8];
int g_regexNumCaptureGroups = 0;

// Internal static error buffer (128 bytes)
static char s_error_buf[128];

static void set_error(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vsnprintf(s_error_buf, sizeof(s_error_buf), fmt, args);
    va_end(args);
}

char const *regex_get_error(void) {
    return s_error_buf;
}

// ============================================================================
// Text Reader & Sliding Window (128 Blocks)
// ============================================================================

#define WINDOW_SIZE 128

typedef struct {
    unsigned line_num;
    unsigned len;
    const char *ptr;
    int valid;
} WindowBlock;

typedef struct {
    RegexGetLineCallback callback;
    void *user_data;

    // For flat haystack searches
    const char *haystack;
    unsigned haystack_len;

    WindowBlock window[WINDOW_SIZE];
} TextReader;

static void text_reader_init_callback(TextReader *tr, RegexGetLineCallback cb, void *user_data) {
    tr->callback = cb;
    tr->user_data = user_data;
    tr->haystack = NULL;
    tr->haystack_len = 0;
    memset(tr->window, 0, sizeof(tr->window));
}

static void text_reader_init_haystack(TextReader *tr, const char *haystack, unsigned len) {
    tr->callback = NULL;
    tr->user_data = NULL;
    tr->haystack = haystack;
    tr->haystack_len = len;
    memset(tr->window, 0, sizeof(tr->window));
}

static const char *text_reader_get_line(TextReader *tr, unsigned line_num, unsigned *len_out) {
    unsigned slot = line_num % WINDOW_SIZE;
    if (tr->window[slot].valid && tr->window[slot].line_num == line_num) {
        *len_out = tr->window[slot].len;
        return tr->window[slot].ptr;
    }

    {
        const char *line_ptr = NULL;
        unsigned line_len = 0;

        if (tr->callback) {
            line_ptr = tr->callback(line_num, &line_len, tr->user_data);
        }
        else {
            // Scan flat haystack for line_num (1-indexed)
            unsigned cur_line = 1;
            unsigned idx = 0;
            while (cur_line < line_num && idx < tr->haystack_len) {
                if (tr->haystack[idx] == '\n') {
                    cur_line++;
                }
                idx++;
            }
            if (cur_line == line_num && idx <= tr->haystack_len) {
                line_ptr = &tr->haystack[idx];
                {
                    unsigned start_idx = idx;
                    while (idx < tr->haystack_len && tr->haystack[idx] != '\n' && tr->haystack[idx] != '\r') {
                        idx++;
                    }
                    line_len = idx - start_idx;
                }
            }
            else {
                return NULL;
            }
        }

        if (!line_ptr) return NULL;

        tr->window[slot].line_num = line_num;
        tr->window[slot].ptr = line_ptr;
        tr->window[slot].len = line_len;
        tr->window[slot].valid = 1;

        *len_out = line_len;
        return line_ptr;
    }
}

// ============================================================================
// Text Position & Character Navigation
// ============================================================================

static int text_get_char(TextReader *tr, RegexLocation pos) {
    unsigned line_len = 0;
    const char *line = text_reader_get_line(tr, pos.line, &line_len);
    if (!line) return -1; // EOF

    if (pos.column <= line_len) {
        return (unsigned char)line[pos.column - 1];
    }
    else if (pos.column == line_len + 1) {
        return '\n'; // Implicit newline at end of line
    }
    return -1;
}

static int text_pos_advance(TextReader *tr, RegexLocation *pos) {
    unsigned line_len = 0;
    const char *line = text_reader_get_line(tr, pos->line, &line_len);
    if (!line) return 0;

    if (pos->column <= line_len + 1) {
        pos->column++;
        // If we moved past the newline, advance to next line column 1
        if (pos->column > line_len + 1) {
            unsigned next_len = 0;
            const char *next_line = text_reader_get_line(tr, pos->line + 1, &next_len);
            if (!next_line) {
                return 0; // End of text
            }
            pos->line++;
            pos->column = 1;
        }
        return 1;
    }
    return 0;
}

// ============================================================================
// Abstract Syntax Tree (AST) & Parser
// ============================================================================

typedef enum {
    NODE_LITERAL,
    NODE_ANY,
    NODE_CLASS,
    NODE_CONCAT,
    NODE_ALT,
    NODE_STAR,
    NODE_PLUS,
    NODE_OPT,
    NODE_GROUP
} NodeType;

typedef struct ASTNode ASTNode;

struct ASTNode {
    NodeType type;
    int group_index;
    char literal_char;
    int negate_class;
    unsigned char class_bits[32]; // 256 bits for Latin-1
    ASTNode *left;
    ASTNode *right;
};

struct CompiledRegex {
    ASTNode *root;
    char const *pattern;
    int num_capture_groups;
};

static ASTNode *make_node(NodeType type, ASTNode *left, ASTNode *right) {
    ASTNode *n = (ASTNode *)calloc(1, sizeof(ASTNode));
    if (!n) return NULL;
    n->type = type;
    n->left = left;
    n->right = right;
    return n;
}

static ASTNode *make_literal_node(char c) {
    ASTNode *n = make_node(NODE_LITERAL, NULL, NULL);
    if (n) n->literal_char = c;
    return n;
}

static void set_bit(unsigned char *bits, int c) {
    bits[c >> 3] |= (1 << (c & 7));
}

static int test_bit(const unsigned char *bits, int c) {
    if (c < 0 || c > 255) return 0;
    return (bits[c >> 3] & (1 << (c & 7))) != 0;
}

static void add_digit_class(unsigned char *bits) {
    int c;
    for (c = '0'; c <= '9'; c++) set_bit(bits, c);
}

static void add_word_class(unsigned char *bits) {
    int c;
    for (c = 'a'; c <= 'z'; c++) set_bit(bits, c);
    for (c = 'A'; c <= 'Z'; c++) set_bit(bits, c);
    for (c = '0'; c <= '9'; c++) set_bit(bits, c);
    set_bit(bits, '_');
}

static void add_space_class(unsigned char *bits) {
    set_bit(bits, ' ');
    set_bit(bits, '\t');
    set_bit(bits, '\n');
    set_bit(bits, '\r');
    set_bit(bits, '\f');
    set_bit(bits, '\v');
}

// Forward declarations
static void free_node_tree(ASTNode *node);
static ASTNode *parse_alt(const char **p, int *group_count);
static ASTNode *parse_concat(const char **p, int *group_count);
static ASTNode *parse_quantified(const char **p, int *group_count);
static ASTNode *parse_atom(const char **p, int *group_count);

static ASTNode *parse_atom(const char **p, int *group_count) {
    if (!**p) return NULL;

    if (**p == '(') {
        ASTNode *sub;
        ASTNode *node;
        int cur_group;

        (*p)++;
        (*group_count)++;
        if (*group_count > 7) {
            set_error("Too many capture groups (max 7 allowed).");
            return NULL;
        }
        cur_group = *group_count;
        sub = parse_alt(p, group_count);
        if (!sub) return NULL;
        if (**p != ')') {
            set_error("Unmatched parenthesis.");
            free_node_tree(sub);
            return NULL;
        }
        (*p)++;
        node = make_node(NODE_GROUP, sub, NULL);
        node->group_index = cur_group;
        return node;
    }

    if (**p == '.') {
        (*p)++;
        return make_node(NODE_ANY, NULL, NULL);
    }

    if (**p == '[') {
        ASTNode *n;
        (*p)++;
        n = make_node(NODE_CLASS, NULL, NULL);
        if (!n) return NULL;
        if (**p == '^') {
            n->negate_class = 1;
            (*p)++;
        }
        while (**p && **p != ']') {
            if (**p == '\\') {
                char esc;
                (*p)++;
                if (!**p) {
                    set_error("Unterminated character class.");
                    free(n);
                    return NULL;
                }
                esc = *(*p)++;
                if (esc == 'd') add_digit_class(n->class_bits);
                else if (esc == 'w') add_word_class(n->class_bits);
                else if (esc == 's') add_space_class(n->class_bits);
                else if (esc == 'D') {
                    int i;
                    for (i = 0; i < 256; i++) if (!((i >= '0' && i <= '9'))) set_bit(n->class_bits, i);
                }
                else if (esc == 'W') {
                    int i;
                    for (i = 0; i < 256; i++) if (!((i >= 'a' && i <= 'z') || (i >= 'A' && i <= 'Z') || (i >= '0' && i <= '9') || i == '_')) set_bit(n->class_bits, i);
                }
                else if (esc == 'S') {
                    int i;
                    for (i = 0; i < 256; i++) if (!(i == ' ' || i == '\t' || i == '\n' || i == '\r' || i == '\f' || i == '\v')) set_bit(n->class_bits, i);
                }
                else {
                    set_bit(n->class_bits, (unsigned char)esc);
                }
            }
            else if (**p && (*p)[1] == '-' && (*p)[2] && (*p)[2] != ']') {
                unsigned char start = **p;
                unsigned char end = (*p)[2];
                int i;
                *p += 3;
                for (i = start; i <= end; i++) set_bit(n->class_bits, i);
            }
            else {
                set_bit(n->class_bits, (unsigned char)**p);
                (*p)++;
            }
        }
        if (**p == ']') (*p)++;
        else {
            set_error("Unterminated character class.");
            free(n);
            return NULL;
        }
        return n;
    }

    if (**p == '\\') {
        char esc;
        (*p)++;
        if (!**p) {
            set_error("Trailing backslash.");
            return NULL;
        }
        esc = *(*p)++;
        if (esc == 'd') {
            ASTNode *n = make_node(NODE_CLASS, NULL, NULL);
            if (n) add_digit_class(n->class_bits);
            return n;
        }
        else if (esc == 'D') {
            ASTNode *n = make_node(NODE_CLASS, NULL, NULL);
            if (n) {
                add_digit_class(n->class_bits);
                n->negate_class = 1;
            }
            return n;
        }
        else if (esc == 'w') {
            ASTNode *n = make_node(NODE_CLASS, NULL, NULL);
            if (n) add_word_class(n->class_bits);
            return n;
        }
        else if (esc == 'W') {
            ASTNode *n = make_node(NODE_CLASS, NULL, NULL);
            if (n) {
                add_word_class(n->class_bits);
                n->negate_class = 1;
            }
            return n;
        }
        else if (esc == 's') {
            ASTNode *n = make_node(NODE_CLASS, NULL, NULL);
            if (n) add_space_class(n->class_bits);
            return n;
        }
        else if (esc == 'S') {
            ASTNode *n = make_node(NODE_CLASS, NULL, NULL);
            if (n) {
                add_space_class(n->class_bits);
                n->negate_class = 1;
            }
            return n;
        }
        return make_literal_node(esc);
    }

    {
        char c = *(*p)++;
        return make_literal_node(c);
    }
}

static ASTNode *parse_quantified(const char **p, int *group_count) {
    ASTNode *atom = parse_atom(p, group_count);
    if (!atom) return NULL;

    if (**p == '*') {
        (*p)++;
        return make_node(NODE_STAR, atom, NULL);
    }
    else if (**p == '+') {
        (*p)++;
        return make_node(NODE_PLUS, atom, NULL);
    }
    else if (**p == '?') {
        (*p)++;
        return make_node(NODE_OPT, atom, NULL);
    }
    return atom;
}

static ASTNode *parse_concat(const char **p, int *group_count) {
    ASTNode *left = NULL;
    while (**p && **p != ')' && **p != '|') {
        ASTNode *atom = parse_quantified(p, group_count);
        if (!atom) {
            if (left) free_node_tree(left);
            return NULL;
        }
        if (!left) {
            left = atom;
        }
        else {
            left = make_node(NODE_CONCAT, left, atom);
        }
    }
    return left;
}

static ASTNode *parse_alt(const char **p, int *group_count) {
    ASTNode *left = parse_concat(p, group_count);
    if (!left) return NULL;

    while (**p == '|') {
        (*p)++;
        {
            ASTNode *right = parse_concat(p, group_count);
            if (!right) {
                free_node_tree(left);
                return NULL;
            }
            left = make_node(NODE_ALT, left, right);
        }
    }
    return left;
}

static void free_node_tree(ASTNode *node) {
    if (!node) return;
    free_node_tree(node->left);
    free_node_tree(node->right);
    free(node);
}

CompiledRegex *regex_compile(const char *pattern) {
    int group_count = 0;
    const char *p;
    ASTNode *root;
    CompiledRegex *compiled;

    if (!pattern) {
        set_error("Null pattern provided.");
        return NULL;
    }
    p = pattern;
    root = parse_alt(&p, &group_count);
    if (!root) return NULL;

    compiled = (CompiledRegex *)malloc(sizeof(CompiledRegex));
    if (!compiled) {
        free_node_tree(root);
        set_error("Memory allocation failed.");
        return NULL;
    }
    compiled->root = root;
    compiled->pattern = strdup(pattern);
    compiled->num_capture_groups = group_count;
    return compiled;
}

void regex_free(CompiledRegex *regex) {
    if (!regex) return;
    free_node_tree(regex->root);
    free(regex);
}

// ============================================================================
// Backtracking Match Engine
// ============================================================================

#define MAX_RECURSION_DEPTH 250

static int match_node(TextReader *tr, const ASTNode *node, RegexLocation *pos, RegexCaptureGroup *groups, int depth);

static int match_quantified_internal(TextReader *tr, const ASTNode *sub, const ASTNode *right_cont, RegexLocation *pos, RegexCaptureGroup *groups, int depth, int min_matches, int allow_multiple) {
    RegexLocation pos_history[128];
    RegexCaptureGroup group_history[128][8];
    int count = 0;
    int i;

    pos_history[0] = *pos;
    memcpy(group_history[0], groups, sizeof(group_history[0]));

    while (count < 127) {
        RegexLocation next_pos = pos_history[count];
        RegexCaptureGroup temp_groups[8];
        int res;

        memcpy(temp_groups, group_history[count], sizeof(temp_groups));
        res = match_node(tr, sub, &next_pos, temp_groups, depth + 1);
        if (res <= 0) break;
        if (next_pos.line == pos_history[count].line && next_pos.column == pos_history[count].column) {
            break; // Prevent infinite loops on zero-width matches
        }
        count++;
        pos_history[count] = next_pos;
        memcpy(group_history[count], temp_groups, sizeof(temp_groups));
        if (!allow_multiple) break;
    }

    if (count < min_matches) {
        return 0;
    }

    for (i = count; i >= min_matches; i--) {
        RegexLocation test_pos = pos_history[i];
        RegexCaptureGroup test_groups[8];
        int res;

        memcpy(test_groups, group_history[i], sizeof(test_groups));
        if (right_cont) {
            res = match_node(tr, right_cont, &test_pos, test_groups, depth + 1);
        }
        else {
            res = 1;
        }
        if (res < 0) return res;
        if (res > 0) {
            *pos = test_pos;
            memcpy(groups, test_groups, sizeof(groups));
            return 1;
        }
    }

    return 0;
}

static int match_node(TextReader *tr, const ASTNode *node, RegexLocation *pos, RegexCaptureGroup *groups, int depth) {
    if (depth > MAX_RECURSION_DEPTH) {
        return -2;
    }
    if (!node) return 1;

    switch (node->type) {
    case NODE_LITERAL: {
                           int c = text_get_char(tr, *pos);
                           if (c == (unsigned char)node->literal_char) {
                               return text_pos_advance(tr, pos);
                           }
                           return 0;
    }
    case NODE_ANY: {
                       int c = text_get_char(tr, *pos);
                       if (c != -1 && c != '\n') {
                           return text_pos_advance(tr, pos);
                       }
                       return 0;
    }
    case NODE_CLASS: {
                         int c = text_get_char(tr, *pos);
                         int matches;
                         if (c == -1) return 0;
                         matches = test_bit(node->class_bits, c);
                         if (node->negate_class) matches = !matches;
                         if (matches) {
                             return text_pos_advance(tr, pos);
                         }
                         return 0;
    }
    case NODE_CONCAT: {
                          if (node->left->type == NODE_STAR || node->left->type == NODE_PLUS || node->left->type == NODE_OPT) {
                              int min_m = (node->left->type == NODE_PLUS) ? 1 : 0;
                              int allow_m = (node->left->type == NODE_OPT) ? 0 : 1;
                              return match_quantified_internal(tr, node->left->left, node->right, pos, groups, depth, min_m, allow_m);
                          }
                          else {
                              RegexLocation saved_pos = *pos;
                              RegexCaptureGroup saved_groups[8];
                              int res;
                              memcpy(saved_groups, groups, sizeof(saved_groups));

                              res = match_node(tr, node->left, pos, groups, depth + 1);
                              if (res < 0) return res;
                              if (res > 0) {
                                  res = match_node(tr, node->right, pos, groups, depth + 1);
                                  if (res < 0) return res;
                                  if (res > 0) return 1;
                              }
                              *pos = saved_pos;
                              memcpy(groups, saved_groups, sizeof(saved_groups));
                              return 0;
                          }
    }
    case NODE_ALT: {
                       RegexLocation saved_pos = *pos;
                       RegexCaptureGroup saved_groups[8];
                       int res;
                       memcpy(saved_groups, groups, sizeof(saved_groups));

                       res = match_node(tr, node->left, pos, groups, depth + 1);
                       if (res < 0) return res;
                       if (res > 0) return 1;

                       *pos = saved_pos;
                       memcpy(groups, saved_groups, sizeof(saved_groups));

                       res = match_node(tr, node->right, pos, groups, depth + 1);
                       if (res < 0) return res;
                       if (res > 0) return 1;

                       return 0;
    }
    case NODE_STAR:
        return match_quantified_internal(tr, node->left, NULL, pos, groups, depth, 0, 1);
    case NODE_PLUS:
        return match_quantified_internal(tr, node->left, NULL, pos, groups, depth, 1, 1);
    case NODE_OPT:
        return match_quantified_internal(tr, node->left, NULL, pos, groups, depth, 0, 0);
    case NODE_GROUP: {
                         int g_idx = node->group_index;
                         RegexLocation start_pos = *pos;
                         int res = match_node(tr, node->left, pos, groups, depth + 1);
                         if (res < 0) return res;
                         if (res > 0) {
                             if (g_idx >= 0 && g_idx < 8) {
                                 groups[g_idx].start = start_pos;
                                 groups[g_idx].end = *pos;
                             }
                             return 1;
                         }
                         return 0;
    }
    }
    return 0;
}

static int execute_search(const CompiledRegex *regex, TextReader *tr) {
    RegexLocation start_pos;
    start_pos.line = 1;
    start_pos.column = 1;

    while (1) {
        unsigned dummy_len = 0;
        unsigned line_len;
        RegexLocation cur_pos;
        RegexCaptureGroup local_groups[8];
        int match_res;

        if (!text_reader_get_line(tr, start_pos.line, &dummy_len)) {
            break;
        }

        cur_pos = start_pos;
        memset(local_groups, 0, sizeof(local_groups));
        local_groups[0].start = start_pos;

        match_res = match_node(tr, regex->root, &cur_pos, local_groups, 0);
        if (match_res < 0) {
            set_error("Stack overflow during matching phase.");
            return match_res;
        }
        if (match_res > 0) {
            int i;
            local_groups[0].end = cur_pos;
            for (i = 0; i < 8; i++) {
                g_regexCaptureGroups[i] = local_groups[i];
            }
            g_regexNumCaptureGroups = 1 + regex->num_capture_groups;
            return 1;
        }

        line_len = 0;
        text_reader_get_line(tr, start_pos.line, &line_len);
        if (start_pos.column <= line_len + 1) {
            start_pos.column++;
            if (start_pos.column > line_len + 1) {
                start_pos.line++;
                start_pos.column = 1;
            }
        }
        else {
            start_pos.line++;
            start_pos.column = 1;
        }
    }

    g_regexNumCaptureGroups = 0;
    memset(g_regexCaptureGroups, 0, sizeof(g_regexCaptureGroups));
    return 0;
}

int regex_search(const CompiledRegex *regex, char const *haystack, unsigned haystack_len) {
    TextReader tr;
    if (!regex) {
        set_error("Null compiled regex passed to regex_search.");
        return -1;
    }
    text_reader_init_haystack(&tr, haystack, haystack_len);
    return execute_search(regex, &tr);
}

int regex_search_with_callback(const CompiledRegex *regex,
    RegexGetLineCallback callback,
    void *user_data) {
    TextReader tr;
    if (!regex || !callback) {
        set_error("Null arguments passed to regex_search_with_callback.");
        return -1;
    }
    text_reader_init_callback(&tr, callback, user_data);
    return execute_search(regex, &tr);
}
