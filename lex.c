/*
 * lex.c — Lexer for mcc (native Maynix + host compatible)
 */
#include "lex.h"

typedef struct {
    const char *kw;
    tok_kind_t  kind;
} kw_entry_t;

static const kw_entry_t keywords[] = {
    {"void", TOK_VOID}, {"char", TOK_CHAR}, {"short", TOK_SHORT},
    {"int", TOK_INT}, {"long", TOK_LONG},
    {"signed", TOK_SIGNED}, {"__signed__", TOK_SIGNED},
    {"unsigned", TOK_UNSIGNED}, {"float", TOK_FLOAT}, {"double", TOK_DOUBLE},
    {"_Bool", TOK_BOOL},
    {"const", TOK_CONST}, {"__const__", TOK_CONST},
    {"volatile", TOK_VOLATILE}, {"__volatile__", TOK_VOLATILE},
    {"static", TOK_STATIC}, {"extern", TOK_EXTERN},
    {"inline", TOK_INLINE}, {"__inline__", TOK_INLINE},
    {"register", TOK_REGISTER},
    {"struct", TOK_STRUCT}, {"union", TOK_UNION},
    {"enum", TOK_ENUM}, {"typedef", TOK_TYPEDEF}, {"sizeof", TOK_SIZEOF},
    {"if", TOK_IF}, {"else", TOK_ELSE}, {"while", TOK_WHILE}, {"do", TOK_DO},
    {"for", TOK_FOR}, {"switch", TOK_SWITCH}, {"case", TOK_CASE},
    {"default", TOK_DEFAULT}, {"break", TOK_BREAK}, {"continue", TOK_CONTINUE},
    {"return", TOK_RETURN}, {"goto", TOK_GOTO},
    {"asm", TOK_ASM}, {"__asm__", TOK_ASM}, {"__asm", TOK_ASM},
    {NULL, TOK_EOF}
};

static tok_kind_t lookup_kw(const char *s, size_t len) {
    for (int i = 0; keywords[i].kw; i++) {
        if ((size_t)strlen(keywords[i].kw) == len && memcmp(keywords[i].kw, s, len) == 0) {
            return keywords[i].kind;
        }
    }
    return TOK_IDENT;
}

static int parse_escape(const char **p) {
    (*p)++; /* skip '\' */
    char c = **p;
    if (!c) return 0;
    if (c >= '0' && c <= '7') {
        int val = 0;
        int cnt = 0;
        while (**p >= '0' && **p <= '7' && cnt < 3) {
            val = val * 8 + (**p - '0');
            (*p)++;
            cnt++;
        }
        return val;
    }
    (*p)++;
    switch (c) {
        case 'n': return '\n';
        case 't': return '\t';
        case 'r': return '\r';
        case '\\': return '\\';
        case '\'': return '\'';
        case '"': return '"';
        case 'a': return '\a';
        case 'b': return '\b';
        case 'f': return '\f';
        case 'v': return '\v';
        case 'e': return 27;
        case 'x': {
            int val = 0;
            while (isxdigit((unsigned char)**p)) {
                char h = **p;
                val *= 16;
                if (h >= '0' && h <= '9') val += h - '0';
                else if (h >= 'a' && h <= 'f') val += h - 'a' + 10;
                else val += h - 'A' + 10;
                (*p)++;
            }
            return val;
        }
        default: return (unsigned char)c;
    }
}

static token_t *new_tok(mcc_arena_t *a, tok_kind_t kind, const char *text, size_t len, const char *file, int line, int col) {
    token_t *t = arena_alloc(a, sizeof(token_t));
    t->kind = kind;
    t->text = arena_strndup(a, text, len);
    t->len = len;
    t->file = file;
    t->line = line;
    t->col = col;
    return t;
}

/* Pure-integer decimal -> IEEE-754 binary32 converter (no host strtof needed) */
static unsigned int parse_f32_bits(const char *s, int len) {
#ifndef __MAYN__
    char tmp[128];
    int n = len < 127 ? len : 127;
    memcpy(tmp, s, (size_t)n);
    tmp[n] = '\0';
    float f = (float)strtod(tmp, NULL);
    unsigned int u = 0;
    memcpy(&u, &f, 4);
    return u;
#else
    /* Portable integer mantissa/exponent parser for native MAYN self-hosting */
    unsigned int mant = 0;
    int dec_exp = 0, seen_dot = 0, i = 0, sig = 0;
    while (i < len) {
        char c = s[i];
        if (c == '.') { seen_dot = 1; i++; continue; }
        if (c == 'e' || c == 'E' || c == 'f' || c == 'F') break;
        if (c >= '0' && c <= '9') {
            int d = c - '0';
            if (sig < 8) {
                mant = mant * 10u + (unsigned int)d;
                if (mant > 0) sig++;
                if (seen_dot) dec_exp--;
            } else if (!seen_dot) {
                dec_exp++;
            }
        }
        i++;
    }
    if (i < len && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        int esign = 1, eval = 0;
        if (i < len && s[i] == '-') { esign = -1; i++; }
        else if (i < len && s[i] == '+') i++;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            eval = eval * 10 + (s[i++] - '0');
        }
        dec_exp += esign * eval;
    }
    if (mant == 0) return 0u;
    int bin_exp = 0;
    while (mant < 0x01000000u) { mant <<= 1; bin_exp--; }
    while (mant >= 0x02000000u) { mant >>= 1; bin_exp++; }
    while (dec_exp > 0) {
        mant = ((mant >> 2) * 5u) + (((mant & 3u) * 5u) >> 2);
        bin_exp += 3;
        while (mant >= 0x02000000u) { mant >>= 1; bin_exp++; }
        dec_exp--;
    }
    while (dec_exp < 0) {
        unsigned int q = 0, rem = 0, k;
        mant <<= 3; bin_exp -= 3;
        if (mant >= 0x02000000u) { mant >>= 1; bin_exp++; }
        for (k = 0; k < 25; k++) {
            rem = (rem << 1) | ((mant >> (24 - k)) & 1u);
            q <<= 1;
            if (rem >= 10u) { rem -= 10u; q |= 1u; }
        }
        mant = q;
        while (mant > 0 && mant < 0x01000000u) { mant <<= 1; bin_exp--; }
        dec_exp++;
    }
    int exp_bias = bin_exp + 24 + 127 - 1;
    if (exp_bias <= 0) return 0u;
    if (exp_bias >= 255) return 0x7F800000u;
    unsigned int frac = (mant + 1u) >> 1;
    if (frac >= 0x01000000u) { frac >>= 1; exp_bias++; }
    if (exp_bias >= 255) return 0x7F800000u;
    return ((unsigned int)exp_bias << 23) | (frac & 0x007FFFFFu);
#endif
}

token_t *lex_tokenize(mcc_arena_t *arena, const char *src, const char *filename) {
    token_t head;
    memset(&head, 0, sizeof(head));
    token_t *cur = &head;
    const char *p = src;
    const char *cur_file = filename;
    const char *line_start = src;
    int line = 1;
    int at_bol = 1;

    while (*p) {
        if (*p == '\n') { line++; p++; line_start = p; at_bol = 1; continue; }
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\v' || *p == '\f') {
            p++;
            continue;
        }

        /* Line markers emitted by pp.c: # <line> ["<file>"] or #line <line> ["<file>"] */
        if (at_bol && *p == '#') {
            const char *q = p + 1;
            while (*q == ' ' || *q == '\t') q++;
            if (strncmp(q, "line", 4) == 0 && (q[4] == ' ' || q[4] == '\t')) {
                q += 4;
                while (*q == ' ' || *q == '\t') q++;
            }
            if (isdigit((unsigned char)*q)) {
                int new_line = 0;
                while (isdigit((unsigned char)*q)) {
                    new_line = new_line * 10 + (*q - '0');
                    q++;
                }
                while (*q == ' ' || *q == '\t') q++;
                if (*q == '"') {
                    q++;
                    const char *fstart = q;
                    while (*q && *q != '"' && *q != '\n') q++;
                    if (q > fstart) cur_file = arena_strndup(arena, fstart, (size_t)(q - fstart));
                    if (*q == '"') q++;
                }
                while (*q && *q != '\n') q++;
                if (*q == '\n') q++;
                line = (new_line > 0) ? new_line : line;
                p = q;
                line_start = p;
                at_bol = 1;
                continue;
            }
            while (*q && *q != '\n') q++;
            if (*q == '\n') { q++; line++; }
            p = q;
            line_start = p;
            at_bol = 1;
            continue;
        }

        int col = (int)(p - line_start) + 1;
        at_bol = 0;

        /* Identifier or keyword */
        if (isalpha((unsigned char)*p) || *p == '_') {
            const char *start = p;
            while (isalnum((unsigned char)*p) || *p == '_') p++;
            size_t len = (size_t)(p - start);
            tok_kind_t k = lookup_kw(start, len);
            cur = cur->next = new_tok(arena, k, start, len, cur_file, line, col);
            continue;
        }

        /* Numeric literal */
        if (isdigit((unsigned char)*p) || (p[0] == '.' && isdigit((unsigned char)p[1]))) {
            const char *start = p;
            int is_hex = (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'));
            int is_bin = (p[0] == '0' && (p[1] == 'b' || p[1] == 'B'));
            if (!is_hex && !is_bin) {
                const char *q = p;
                int is_flt = 0;
                while (isdigit((unsigned char)*q)) q++;
                if (*q == '.') {
                    is_flt = 1; q++;
                    while (isdigit((unsigned char)*q)) q++;
                }
                if (*q == 'e' || *q == 'E') {
                    is_flt = 1; q++;
                    if (*q == '+' || *q == '-') q++;
                    while (isdigit((unsigned char)*q)) q++;
                }
                if (is_flt) {
                    if (*q == 'f' || *q == 'F' || *q == 'l' || *q == 'L') q++;
                    token_t *t = new_tok(arena, TOK_FLOAT_LIT, start, (size_t)(q - start), cur_file, line, col);
                    t->fval = parse_f32_bits(start, (int)(q - start));
                    p = q;
                    cur = cur->next = t;
                    continue;
                }
            }
            mcc_uword_t val = 0;
            if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
                p += 2;
                while (isxdigit((unsigned char)*p)) {
                    char c = *p++;
                    val <<= 4;
                    if (c >= '0' && c <= '9') val |= (mcc_uword_t)(c - '0');
                    else if (c >= 'a' && c <= 'f') val |= (mcc_uword_t)(c - 'a' + 10);
                    else val |= (mcc_uword_t)(c - 'A' + 10);
                }
            } else if (p[0] == '0' && (p[1] == 'b' || p[1] == 'B')) {
                p += 2;
                while (*p == '0' || *p == '1') {
                    val = (val << 1) | (mcc_uword_t)(*p++ - '0');
                }
            } else if (p[0] == '0') {
                p++;
                while (*p >= '0' && *p <= '7') {
                    val = (val << 3) | (mcc_uword_t)(*p++ - '0');
                }
            } else {
                while (isdigit((unsigned char)*p)) {
                    val = val * 10 + (mcc_uword_t)(*p++ - '0');
                }
            }
            int is_u = 0, is_l = 0;
            while (*p == 'u' || *p == 'U' || *p == 'l' || *p == 'L') {
                if (*p == 'u' || *p == 'U') is_u = 1;
                if (*p == 'l' || *p == 'L') is_l++;
                p++;
            }
            token_t *t = new_tok(arena, TOK_NUM, start, (size_t)(p - start), cur_file, line, col);
            t->ival = val;
            t->is_unsigned = is_u;
            t->is_long = is_l;
            cur = cur->next = t;
            continue;
        }

        /* Char literal */
        if (*p == '\'') {
            const char *start = p++;
            int val = 0;
            if (*p == '\\') val = parse_escape(&p);
            else if (*p && *p != '\n') val = (unsigned char)*p++;
            if (*p == '\'') {
                p++;
            } else {
                mcc_error_at(cur_file, line, col, "unterminated character literal");
            }
            token_t *t = new_tok(arena, TOK_NUM, start, (size_t)(p - start), cur_file, line, col);
            t->ival = (mcc_uword_t)val;
            cur = cur->next = t;
            continue;
        }

        /* String literal (with adjacent string concatenation) */
        if (*p == '"') {
            sbuf_t sb;
            sb_init(&sb);
            int str_line = line;
            int str_col = col;
            for (;;) {
                p++; /* skip '"' */
                while (*p && *p != '"') {
                    if (*p == '\n') {
                        mcc_error_at(cur_file, str_line, str_col, "unterminated string literal");
                        line++; p++; line_start = p;
                        break;
                    }
                    if (*p == '\\') sb_putc(&sb, (char)parse_escape(&p));
                    else sb_putc(&sb, *p++);
                }
                if (*p == '"') p++;
                else if (!*p) mcc_error_at(cur_file, str_line, str_col, "unterminated string literal");
                while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
                    if (*p == '\n') { line++; p++; line_start = p; continue; }
                    p++;
                }
                if (*p != '"') break;
            }
            const char *sdata = sb.data ? sb.data : "";
            token_t *t = new_tok(arena, TOK_STR, sdata, sb.len, cur_file, str_line, str_col);
            sb_free(&sb);
            cur = cur->next = t;
            continue;
        }

        /* Multi-char operators */
        const char *start = p;
        tok_kind_t k = TOK_EOF;
        if (p[0] == '.' && p[1] == '.' && p[2] == '.') { k = TOK_ELLIPSIS; p += 3; }
        else if (p[0] == '<' && p[1] == '<' && p[2] == '=') { k = TOK_LSH_ASSIGN; p += 3; }
        else if (p[0] == '>' && p[1] == '>' && p[2] == '=') { k = TOK_RSH_ASSIGN; p += 3; }
        else if (p[0] == '-' && p[1] == '>') { k = TOK_ARROW; p += 2; }
        else if (p[0] == '+' && p[1] == '+') { k = TOK_INC; p += 2; }
        else if (p[0] == '-' && p[1] == '-') { k = TOK_DEC; p += 2; }
        else if (p[0] == '<' && p[1] == '<') { k = TOK_LSHIFT; p += 2; }
        else if (p[0] == '>' && p[1] == '>') { k = TOK_RSHIFT; p += 2; }
        else if (p[0] == '&' && p[1] == '&') { k = TOK_LAND; p += 2; }
        else if (p[0] == '|' && p[1] == '|') { k = TOK_LOR; p += 2; }
        else if (p[0] == '=' && p[1] == '=') { k = TOK_EQ; p += 2; }
        else if (p[0] == '!' && p[1] == '=') { k = TOK_NE; p += 2; }
        else if (p[0] == '<' && p[1] == '=') { k = TOK_LE; p += 2; }
        else if (p[0] == '>' && p[1] == '=') { k = TOK_GE; p += 2; }
        else if (p[0] == '+' && p[1] == '=') { k = TOK_ADD_ASSIGN; p += 2; }
        else if (p[0] == '-' && p[1] == '=') { k = TOK_SUB_ASSIGN; p += 2; }
        else if (p[0] == '*' && p[1] == '=') { k = TOK_MUL_ASSIGN; p += 2; }
        else if (p[0] == '/' && p[1] == '=') { k = TOK_DIV_ASSIGN; p += 2; }
        else if (p[0] == '%' && p[1] == '=') { k = TOK_MOD_ASSIGN; p += 2; }
        else if (p[0] == '&' && p[1] == '=') { k = TOK_AND_ASSIGN; p += 2; }
        else if (p[0] == '|' && p[1] == '=') { k = TOK_OR_ASSIGN; p += 2; }
        else if (p[0] == '^' && p[1] == '=') { k = TOK_XOR_ASSIGN; p += 2; }
        else {
            switch (*p++) {
                case '(': k = TOK_LPAREN; break;
                case ')': k = TOK_RPAREN; break;
                case '{': k = TOK_LBRACE; break;
                case '}': k = TOK_RBRACE; break;
                case '[': k = TOK_LBRACK; break;
                case ']': k = TOK_RBRACK; break;
                case ';': k = TOK_SEMI; break;
                case ',': k = TOK_COMMA; break;
                case '.': k = TOK_DOT; break;
                case '?': k = TOK_QMARK; break;
                case ':': k = TOK_COLON; break;
                case '+': k = TOK_PLUS; break;
                case '-': k = TOK_MINUS; break;
                case '*': k = TOK_STAR; break;
                case '/': k = TOK_SLASH; break;
                case '%': k = TOK_PERCENT; break;
                case '&': k = TOK_AMP; break;
                case '|': k = TOK_PIPE; break;
                case '^': k = TOK_CARET; break;
                case '~': k = TOK_TILDE; break;
                case '!': k = TOK_BANG; break;
                case '<': k = TOK_LT; break;
                case '>': k = TOK_GT; break;
                case '=': k = TOK_ASSIGN; break;
                default:
                    mcc_error_at(cur_file, line, col, "unexpected character '%c'", start[0]);
                    continue;
            }
        }
        cur = cur->next = new_tok(arena, k, start, (size_t)(p - start), cur_file, line, col);
    }

    cur->next = new_tok(arena, TOK_EOF, "", 0, cur_file, line, (int)(p - line_start) + 1);
    return head.next;
}
