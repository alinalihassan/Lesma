// Decides whether a newline ends a Lesma statement, as the compiler does: the lexer emits a
// NEWLINE token and the parser (src/liblesma/Frontend/Parser.cpp) lets the next line continue the
// statement when it starts with an infix operator (`continueLineBefore`, `parseInfix`), `.`, `as`,
// `else` or `impl`, or with the `{` of a block. Inside brackets the terminator is never valid, so
// newlines there are plain whitespace.

#include "tree_sitter/parser.h"
#include <stdbool.h>
#include <string.h>

enum TokenType {
  TERMINATOR,
  ERROR_SENTINEL,
};

void* tree_sitter_lesma_external_scanner_create(void) { return NULL; }

void tree_sitter_lesma_external_scanner_destroy(void* payload) { (void) payload; }

unsigned tree_sitter_lesma_external_scanner_serialize(void* payload, char* buffer) {
  (void) payload;
  (void) buffer;
  return 0;
}

void tree_sitter_lesma_external_scanner_deserialize(void* payload, const char* buffer,
                                                    unsigned length) {
  (void) payload;
  (void) buffer;
  (void) length;
}

static bool is_word_char(int32_t c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static bool is_horizontal_space(int32_t c) { return c == ' ' || c == '\t' || c == '\r'; }

// Skips spaces, newlines and comments (looking ahead only: the token already ended). Returns
// false if it stopped at a `/` that starts no comment: a division continuing the statement.
static bool skip_space_and_comments(TSLexer* lexer) {
  for (;;) {
    while (is_horizontal_space(lexer->lookahead) || lexer->lookahead == '\n') {
      lexer->advance(lexer, false);
    }
    if (lexer->lookahead != '/') {
      return true;
    }
    lexer->advance(lexer, false);
    if (lexer->lookahead == '/') {
      while (lexer->lookahead != '\n' && !lexer->eof(lexer)) {
        lexer->advance(lexer, false);
      }
    } else if (lexer->lookahead == '*') {
      lexer->advance(lexer, false);
      int32_t previous = 0;
      while (!lexer->eof(lexer) && !(previous == '*' && lexer->lookahead == '/')) {
        previous = lexer->lookahead;
        lexer->advance(lexer, false);
      }
      lexer->advance(lexer, false);
    } else {
      return false;
    }
  }
}

// Whether the rest of the line assigns (`*p = v`, `**pp += 1`): then a line starting with `*` is
// a statement of its own, not a multiplication continuing the line before.
static bool line_assigns(TSLexer* lexer) {
  int32_t previous = 0;
  while (lexer->lookahead != '\n' && !lexer->eof(lexer)) {
    int32_t const c = lexer->lookahead;
    lexer->advance(lexer, false);
    if (c == '=') {
      int32_t const next = lexer->lookahead;
      // Not `==`, `!=`, `<=`, `>=` or `=>`.
      if (next != '=' && next != '>' && previous != '=' && previous != '!' && previous != '<' &&
          previous != '>') {
        return true;
      }
    }
    previous = c;
  }
  return false;
}

// Whether a line starting at the lexer's position continues the statement before it.
static bool continues_statement(TSLexer* lexer) {
  int32_t const c = lexer->lookahead;
  switch (c) {
  case '.':
  case '+':
  case '-':
  case '%':
  case '^':
  case '|':
  case '&':
  case '<':
  case '>':
  case '{':
    return true;
  case '*':
    return !line_assigns(lexer);
  case '=':
  case '!':
    lexer->advance(lexer, false);
    return lexer->lookahead == '='; // `==`, `!=`; `!x` starts a statement
  case '?':
    lexer->advance(lexer, false);
    return lexer->lookahead == '?';
  default:
    break;
  }
  if (c < 'a' || c > 'z') {
    return false;
  }
  char word[8];
  unsigned length = 0;
  while (is_word_char(lexer->lookahead)) {
    if (length == sizeof(word) - 1) {
      return false; // longer than any keyword below
    }
    word[length++] = (char) lexer->lookahead;
    lexer->advance(lexer, false);
  }
  word[length] = '\0';
  if (strcmp(word, "else") == 0) {
    // `else => ...` is a match's last arm; `} else {` continues an `if`.
    while (is_horizontal_space(lexer->lookahead)) {
      lexer->advance(lexer, false);
    }
    if (lexer->lookahead == '=') {
      lexer->advance(lexer, false);
      return lexer->lookahead != '>';
    }
    return true;
  }
  static const char* const CONTINUATIONS[] = {"and", "or", "as", "is", "impl"};
  for (unsigned i = 0; i < sizeof(CONTINUATIONS) / sizeof(CONTINUATIONS[0]); ++i) {
    if (strcmp(word, CONTINUATIONS[i]) == 0) {
      return true;
    }
  }
  return false;
}

bool tree_sitter_lesma_external_scanner_scan(void* payload, TSLexer* lexer,
                                             const bool* valid_symbols) {
  (void) payload;
  if (valid_symbols[ERROR_SENTINEL] || !valid_symbols[TERMINATOR]) {
    return false;
  }
  while (is_horizontal_space(lexer->lookahead)) {
    lexer->advance(lexer, true);
  }
  if (lexer->lookahead != '\n') {
    // A comment, `\` + newline or `}` comes first, or the statement goes on.
    return false;
  }
  lexer->advance(lexer, false);
  lexer->mark_end(lexer);
  lexer->result_symbol = TERMINATOR;

  if (!skip_space_and_comments(lexer)) {
    return false;
  }
  if (lexer->eof(lexer) || lexer->lookahead == '}') {
    return true;
  }
  return !continues_statement(lexer);
}
