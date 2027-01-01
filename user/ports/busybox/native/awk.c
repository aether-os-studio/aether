#include "command.h"
#include <aether/format.h>
#include <regex.h>

enum value_kind { TEXT, FIELD, NR, FNR, NF, VARIABLE };
struct expression {
    enum value_kind kind;
    char *text;
    size_t field;
};

enum action_kind { PRINT, NEXT, ASSIGN, ADD };
enum phase { RECORD, BEGIN, END };

struct action {
    struct action *next;
    struct expression *values;
    size_t count;
    enum action_kind kind;
    char *variable;
};

struct rule {
    struct rule *next;
    struct action *actions;
    enum phase phase;
    regex_t pattern;
    bool match;
};

struct variable {
    struct variable *next;
    const char *name;
    struct bytes value;
};

struct field {
    const char *text;
    size_t length;
};

struct awk {
    struct rule *rules;
    struct variable *variables;
    struct field *fields;
    size_t count, capacity;
    struct bytes line;
    const char *separator;
    uint64_t nr, fnr;
};

static void skip(const char **p) {
    while (**p == ' ' || **p == '\t' || **p == '\r')
        ++*p;
}

static bool letter(char c) {
    return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool digit(char c) { return c >= '0' && c <= '9'; }

static int token(const char **p, struct bytes *text) {
    const char *start = *p;
    if (!letter(**p))
        return AETHER_INVALID;
    do {
        ++*p;
    } while (letter(**p) || digit(**p));
    return append(text, start, (size_t)(*p - start));
}

static int quoted(const char **p, char end, struct bytes *text) {
    int status = AETHER_OK;
    ++*p;
    while (!status && **p && **p != end) {
        char c = *(*p)++;
        if (c == '\\' && **p) {
            c = *(*p)++;
            if (end == '"') {
                if (c == 'n')
                    c = '\n';
                else if (c == 't')
                    c = '\t';
                else if (c == 'r')
                    c = '\r';
            } else if (c != end)
                status = append(text, "\\", 1);
        }
        if (!status)
            status = append(text, &c, 1);
    }
    if (status)
        return status;
    if (**p != end)
        return AETHER_INVALID;
    ++*p;
    return AETHER_OK;
}

static int expression(const char **p, struct expression *out) {
    skip(p);
    struct bytes text = {0};
    int status = AETHER_OK;
    if (**p == '"') {
        out->kind = TEXT;
        status = quoted(p, '"', &text);
    } else if (**p == '$') {
        ++*p;
        if (!digit(**p))
            return AETHER_INVALID;
        out->kind = FIELD;
        while (digit(**p))
            if (__builtin_mul_overflow(out->field, (size_t)10, &out->field) ||
                __builtin_add_overflow(out->field, (size_t)(*(*p)++ - '0'),
                                       &out->field))
                return AETHER_LIMIT;
    } else if (digit(**p) || **p == '-') {
        const char *start = *p;
        if (**p == '-')
            ++*p;
        if (!digit(**p))
            return AETHER_INVALID;
        while (digit(**p))
            ++*p;
        out->kind = TEXT;
        status = append(&text, start, (size_t)(*p - start));
    } else {
        status = token(p, &text);
        if (!status) {
            out->kind = uequal(text.data, "NR")    ? NR
                        : uequal(text.data, "FNR") ? FNR
                        : uequal(text.data, "NF")  ? NF
                                                   : VARIABLE;
        }
    }
    out->text = text.data;
    return status;
}

static int add_expression(struct action *action, const char **p) {
    size_t size;
    if (__builtin_mul_overflow(action->count + 1, sizeof(*action->values),
                               &size))
        return AETHER_LIMIT;
    struct expression *values = urealloc(action->values, size);
    if (!values)
        return AETHER_NO_MEMORY;
    action->values = values;
    struct expression *value = &values[action->count++];
    *value = (struct expression){0};
    return expression(p, value);
}

static bool boundary(char c) { return !c || c == ';' || c == '}' || c == '\n'; }

static int parse_action(struct action *action, const char **p) {
    struct bytes name = {0};
    int status = token(p, &name);
    action->variable = name.data;
    if (status)
        return status;
    skip(p);
    if (uequal(name.data, "next")) {
        action->kind = NEXT;
    } else if (uequal(name.data, "print")) {
        action->kind = PRINT;
        if (!boundary(**p)) {
            do {
                status = add_expression(action, p);
                if (status)
                    return status;
                skip(p);
            } while (**p == ',' && ++*p);
        }
    } else {
        if (**p == '+' && (*p)[1] == '=') {
            action->kind = ADD;
            ++*p;
        } else {
            action->kind = ASSIGN;
        }
        if (*(*p)++ != '=')
            return AETHER_INVALID;
        status = add_expression(action, p);
    }
    skip(p);
    return status ? status : boundary(**p) ? AETHER_OK : AETHER_INVALID;
}

static void spaces(const char **p) {
    for (;;) {
        skip(p);
        if (**p == '\n' || **p == ';')
            ++*p;
        else
            return;
    }
}

static int compile(struct awk *awk, const char *p) {
    struct rule **end = &awk->rules;
    spaces(&p);
    while (*p) {
        struct rule *rule = ucalloc(1, sizeof(*rule));
        if (!rule)
            return AETHER_NO_MEMORY;
        *end = rule;
        end = &rule->next;
        if (*p == '/') {
            struct bytes pattern = {0};
            int status = quoted(&p, '/', &pattern);
            if (!status &&
                regcomp(&rule->pattern, pattern.data ? pattern.data : "",
                        REG_EXTENDED))
                status = AETHER_INVALID;
            ufree(pattern.data);
            if (status)
                return status;
            rule->match = true;
        } else if (*p != '{') {
            struct bytes phase = {0};
            int status = token(&p, &phase);
            if (!status) {
                if (uequal(phase.data, "BEGIN"))
                    rule->phase = BEGIN;
                else if (uequal(phase.data, "END"))
                    rule->phase = END;
                else
                    status = AETHER_INVALID;
            }
            ufree(phase.data);
            if (status)
                return status;
        }
        skip(&p);
        if (rule->match && boundary(*p) && *p != '}') {
            rule->actions = ucalloc(1, sizeof(*rule->actions));
            if (!rule->actions)
                return AETHER_NO_MEMORY;
            spaces(&p);
            continue;
        }
        if (*p++ != '{')
            return AETHER_INVALID;
        spaces(&p);
        struct action **action = &rule->actions;
        while (*p != '}') {
            *action = ucalloc(1, sizeof(**action));
            if (!*action)
                return AETHER_NO_MEMORY;
            int status = parse_action(*action, &p);
            if (status)
                return status;
            action = &(*action)->next;
            spaces(&p);
        }
        ++p;
        spaces(&p);
    }
    return AETHER_OK;
}

static struct variable *variable(struct awk *awk, const char *name) {
    for (struct variable *v = awk->variables; v; v = v->next)
        if (uequal(v->name, name))
            return v;
    return NULL;
}

static struct field value(struct awk *awk, const struct expression *expr,
                          char *buffer, size_t capacity, bool numeric) {
    uint64_t n;
    switch (expr->kind) {
    case FIELD:
        if (!expr->field)
            return (struct field){awk->line.data, awk->line.size};
        if (expr->field <= awk->count)
            return awk->fields[expr->field - 1];
        break;
    case TEXT:
        if (expr->text)
            return (struct field){expr->text, strlen(expr->text)};
        break;
    case VARIABLE: {
        struct variable *v = variable(awk, expr->text);
        if (v)
            return (struct field){v->value.data, v->value.size};
        return numeric ? (struct field){"0", 1} : (struct field){"", 0};
    }
    case NR:
    case FNR:
    case NF:
        n = expr->kind == NR    ? awk->nr
            : expr->kind == FNR ? awk->fnr
                                : awk->count;
        return (struct field){
            buffer,
            (size_t)usnprintf(buffer, capacity, "%llu", (unsigned long long)n)};
    }
    return (struct field){"", 0};
}

static int64_t integer(struct field field) {
    uint64_t magnitude = 0;
    while (field.length && (*field.text == ' ' || *field.text == '\t')) {
        ++field.text;
        --field.length;
    }
    bool negative = field.length && *field.text == '-';
    if (negative || (field.length && *field.text == '+')) {
        ++field.text;
        --field.length;
    }
    while (field.length-- && digit(*field.text)) {
        uint64_t digit_value = (uint64_t)(*field.text++ - '0');
        if (magnitude > ((uint64_t)INT64_MAX + negative - digit_value) / 10)
            return negative ? INT64_MIN : INT64_MAX;
        magnitude = magnitude * 10 + digit_value;
    }
    return negative ? (int64_t)(0 - magnitude) : (int64_t)magnitude;
}

static int execute(struct awk *awk, enum phase phase) {
    for (struct rule *r = awk->rules; r; r = r->next) {
        if (r->phase != phase)
            continue;
        if (r->match) {
            int matched = regexec(&r->pattern, awk->line.data, 0, NULL, 0);
            if (matched == REG_NOMATCH)
                continue;
            if (matched)
                return matched == REG_ESPACE ? AETHER_NO_MEMORY
                                             : AETHER_INVALID;
        }
        for (struct action *a = r->actions; a; a = a->next) {
            if (a->kind == NEXT)
                return phase == RECORD ? AETHER_OK : AETHER_INVALID;
            char buffer[32];
            int status = AETHER_OK;
            if (a->kind == PRINT) {
                if (!a->count)
                    status = aether_output_write(&output, awk->line.data,
                                                 awk->line.size);
                for (size_t i = 0; i < a->count && !status; ++i) {
                    struct field item = value(awk, &a->values[i], buffer,
                                              sizeof(buffer), false);
                    if (i)
                        status = aether_output_write(&output, " ", 1);
                    if (!status)
                        status = aether_output_write(&output, item.text,
                                                     item.length);
                }
                if (!status)
                    status = aether_output_write(&output, "\n", 1);
            } else {
                struct field item = value(awk, a->values, buffer,
                                          sizeof(buffer), a->kind == ADD);
                struct variable *v = variable(awk, a->variable);
                if (!v) {
                    v = ucalloc(1, sizeof(*v));
                    if (!v)
                        return AETHER_NO_MEMORY;
                    v->name = a->variable;
                    v->next = awk->variables;
                    awk->variables = v;
                }
                if (a->kind == ADD) {
                    int64_t sum;
                    if (__builtin_add_overflow(
                            integer(item),
                            integer(
                                (struct field){v->value.data, v->value.size}),
                            &sum))
                        return AETHER_LIMIT;
                    item = (struct field){
                        buffer, (size_t)usnprintf(buffer, sizeof(buffer),
                                                  "%lld", (long long)sum)};
                }
                if (item.text != v->value.data) {
                    v->value.size = 0;
                    status = append(&v->value, item.text, item.length);
                }
            }
            if (status)
                return status;
        }
    }
    return AETHER_OK;
}

static bool space(char c) { return c == ' ' || c == '\t' || c == '\n'; }

static int split(struct awk *awk) {
    awk->count = 0;
    const char *begin = awk->line.data, *end = begin + awk->line.size;
    const char *sep = awk->separator;
    bool whitespace = uequal(sep, " ");
    size_t length = strlen(sep);
    if (whitespace)
        while (begin < end && space(*begin))
            ++begin;
    while (begin < end || (!whitespace && awk->count && begin == end)) {
        const char *field_end = begin;
        if (!length && field_end < end)
            ++field_end;
        else
            while (field_end < end &&
                   !(whitespace ? space(*field_end)
                                : length <= (size_t)(end - field_end) &&
                                      !memcmp(field_end, sep, length)))
                ++field_end;
        if (awk->count == awk->capacity) {
            size_t count = awk->capacity ? awk->capacity * 2 : 8;
            if (count < awk->capacity ||
                count > SIZE_MAX / sizeof(*awk->fields))
                return AETHER_LIMIT;
            struct field *fields =
                urealloc(awk->fields, count * sizeof(*fields));
            if (!fields)
                return AETHER_NO_MEMORY;
            awk->fields = fields;
            awk->capacity = count;
        }
        awk->fields[awk->count++] =
            (struct field){begin, (size_t)(field_end - begin)};
        if (field_end == end)
            break;
        begin = field_end + length;
        if (whitespace)
            while (begin < end && space(*begin))
                ++begin;
    }
    return AETHER_OK;
}

static int read_file(struct awk *awk, const char *path) {
    struct reader reader = {0};
    int status = input_open(&reader.input, path);
    awk->fnr = 0;
    int64_t n = 0;
    while (!status && (n = next_line(&reader, &awk->line)) > 0) {
        if (awk->line.data[awk->line.size - 1] == '\n')
            awk->line.data[--awk->line.size] = 0;
        if (awk->nr == UINT64_MAX || awk->fnr == UINT64_MAX) {
            status = AETHER_LIMIT;
            break;
        }
        ++awk->nr;
        ++awk->fnr;
        status = split(awk);
        if (!status)
            status = execute(awk, RECORD);
    }
    if (!status && n < 0)
        status = (int)n;
    reader_close(&reader);
    return status ? error(path, status) : AETHER_OK;
}

static void close_awk(struct awk *awk) {
    while (awk->variables) {
        struct variable *v = awk->variables;
        awk->variables = v->next;
        ufree(v->value.data);
        ufree(v);
    }
    while (awk->rules) {
        struct rule *r = awk->rules;
        awk->rules = r->next;
        if (r->match)
            regfree(&r->pattern);
        while (r->actions) {
            struct action *a = r->actions;
            r->actions = a->next;
            for (size_t i = 0; i < a->count; ++i)
                ufree(a->values[i].text);
            ufree(a->values);
            ufree(a->variable);
            ufree(a);
        }
        ufree(r);
    }
    ufree(awk->line.data);
    ufree(awk->fields);
}

int command(int argc, const char *const *argv) {
    struct awk awk = {.separator = " "};
    int i = 1;
    if (i < argc && argv[i][0] == '-' && argv[i][1] == 'F') {
        awk.separator = argv[i++] + 2;
        if (!*awk.separator && i < argc)
            awk.separator = argv[i++];
    }
    if (i == argc)
        return error("usage: awk [-F SEPARATOR] SCRIPT [FILE...]",
                     AETHER_INVALID);
    int status = compile(&awk, argv[i++]);
    if (status)
        error("invalid awk script", status);
    if (!status)
        status = execute(&awk, BEGIN);
    bool reads = false;
    for (struct rule *r = awk.rules; r; r = r->next)
        if (r->phase != BEGIN)
            reads = true;
    if (!status && reads) {
        do {
            status = read_file(&awk, i < argc ? argv[i] : "-");
        } while (!status && ++i < argc);
    }
    if (!status) {
        awk.line.size = 0;
        awk.count = 0;
        status = execute(&awk, END);
    }
    close_awk(&awk);
    return status;
}
