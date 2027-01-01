#pragma once


#ifdef __cplusplus
extern "C"
{
#endif


// Callback type to fetch a line of text.
// line_num indicates which line is being requested.
// line_len_out: filled by callback.
// Returns a pointer to the line data if it exists, otherwise returns NULL.
// The returned line data shall not contain \n or \r.
// The returned line data shall remain valid for the duration of the search,
//   so the regex engine can store and use the returned pointers.
typedef char const *(*RegexGetLineCallback)(unsigned line_num, unsigned *line_len_out, void *user_data);

// Location of a match point (start or end of a capture group)
typedef struct {
    // Both line and column are 1-indexed, eg starting at line 1, column 1.
    unsigned line;
    unsigned column;
} RegexLocation;

// Capture group result
typedef struct {
    RegexLocation start;
    RegexLocation end;
} RegexCaptureGroup;

// Opaque compiled regex structure
typedef struct CompiledRegex CompiledRegex;


// The search functions populate this array. Item zero is the overall match, 
// if there is one. Other items correspond to \1 through \7 in the pattern.
extern RegexCaptureGroup g_regexCaptureGroups[8];

// Is set by regex_search. Will be set to 0 if there is no match. Otherwise
// will be set to 1 + num capture groups in the pattern.
extern int g_regexNumCaptureGroups;


// Compile a regex pattern string. Returns NULL on error and populates an 
// internal error string that can be queried with regex_get_error().
// Up to 7 capture groups are allowed. Any more will abort with an error.
CompiledRegex *regex_compile(const char *pattern);

// Free a compiled regex.
void regex_free(CompiledRegex *regex);

// Returns 1 on match, 0 on no match, <0 on error (e.g., stack overflow).
// Treats LF and CRLF as line breaks. A lone CR is a literal byte.
// Populates g_regexCaptureGroups and g_regexNumCaptureGroups, as described above.
int regex_search(const CompiledRegex *regex, char const *haystack, unsigned haystack_len);

// Same as regex_search, except that instead of providing a single haystack,
// a callback is passed. The regex engine calls the callback to read each
// line of the haystack. The callback line numbers start at 1, and the
// engine inserts a newline between consecutive lines.
int regex_search_with_callback(const CompiledRegex *regex,
    RegexGetLineCallback callback,
    void *user_data);

// Gets a pointer to the internal, statically allocated, error message string. The static
// array is 128 chars long and the message is null terminated.
char const *regex_get_error(void);


#ifdef __cplusplus
}
#endif
