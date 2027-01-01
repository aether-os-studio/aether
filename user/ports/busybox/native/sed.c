#include "command.h"
#include <regex.h>

struct edit {
    struct edit *next;
    regex_t address, pattern;
    char *replacement;
    uint64_t line;
    char action;
    bool addressed, invert, global, print;
};

static void release(struct edit *edit) {
    while (edit) {
        struct edit *next = edit->next;
        if (edit->addressed)
            regfree(&edit->address);
        if (edit->replacement)
            regfree(&edit->pattern);
        ufree(edit->replacement);
        ufree(edit);
        edit = next;
    }
}

static bool separator(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == ';';
}

static int delimited(const char **script, char delimiter, struct bytes *text) {
    int status = append(text, "", 0);
    while (**script && **script != delimiter && !status) {
        const char *p = (*script)++;
        if (*p == '\\' && **script) {
            if (**script != delimiter)
                status = append(text, p, 1);
            p = (*script)++;
        }
        if (!status)
            status = append(text, p, 1);
    }
    if (status)
        return status;
    if (**script != delimiter)
        return AETHER_INVALID;
    ++*script;
    return AETHER_OK;
}

static int compile(struct edit **end, const char *script, int flags) {
    while (*script) {
        if (separator(*script)) {
            ++script;
            continue;
        }
        struct edit *edit = ucalloc(1, sizeof(*edit));
        if (!edit)
            return AETHER_NO_MEMORY;
        *end = edit;
        end = &edit->next;
        if (*script == '/') {
            ++script;
            struct bytes address = {0};
            int status = delimited(&script, '/', &address);
            if (!status && regcomp(&edit->address,
                                   address.data ? address.data : "", flags))
                status = AETHER_INVALID;
            ufree(address.data);
            if (status)
                return status;
            edit->addressed = true;
        } else {
            while (*script >= '0' && *script <= '9') {
                if (__builtin_mul_overflow(edit->line, UINT64_C(10),
                                           &edit->line) ||
                    __builtin_add_overflow(
                        edit->line, (uint64_t)(*script++ - '0'), &edit->line))
                    return AETHER_LIMIT;
            }
        }
        while (*script == ' ' || *script == '\t')
            ++script;
        if (*script == '!') {
            edit->invert = true;
            ++script;
        }
        edit->action = *script;
        if (!*script)
            return AETHER_INVALID;
        ++script;
        if (edit->action == 's') {
            char delimiter = *script;
            if (!delimiter || delimiter == '\n' || delimiter == '\\')
                return AETHER_INVALID;
            ++script;
            struct bytes pattern = {0}, replacement = {0};
            int status = delimited(&script, delimiter, &pattern);
            if (!status)
                status = delimited(&script, delimiter, &replacement);
            while (!status &&
                   (*script == 'g' || *script == 'p' || *script == 'I')) {
                if (*script == 'g')
                    edit->global = true;
                else if (*script == 'p')
                    edit->print = true;
                else
                    flags |= REG_ICASE;
                ++script;
            }
            if (!status && !replacement.data) {
                replacement.data = ucalloc(1, 1);
                if (!replacement.data)
                    status = AETHER_NO_MEMORY;
            }
            if (!status && regcomp(&edit->pattern,
                                   pattern.data ? pattern.data : "", flags))
                status = AETHER_INVALID;
            if (!status)
                edit->replacement = replacement.data;
            else
                ufree(replacement.data);
            ufree(pattern.data);
            flags &= ~REG_ICASE;
            if (status)
                return status;
        } else if (edit->action != 'p' && edit->action != 'd' &&
                   edit->action != 'q')
            return AETHER_INVALID;
        if (*script && !separator(*script))
            return AETHER_INVALID;
    }
    return AETHER_OK;
}

static int replace(struct edit *edit, struct bytes *line, bool *changed) {
    regmatch_t match[10];
    struct bytes result = {0};
    size_t offset = 0;
    int status = 0;
    *changed = false;
    while (!status) {
        const char *text = line->data + offset;
        int result_code =
            regexec(&edit->pattern, text, sizeof(match) / sizeof(*match), match,
                    offset ? REG_NOTBOL : 0);
        if (result_code == REG_NOMATCH)
            break;
        if (result_code) {
            status =
                result_code == REG_ESPACE ? AETHER_NO_MEMORY : AETHER_INVALID;
            break;
        }
        *changed = true;
        status = append(&result, text, (size_t)match[0].rm_so);
        for (const char *p = edit->replacement; *p && !status; ++p) {
            int group = *p == '&' ? 0 : -1;
            if (*p == '\\' && p[1]) {
                ++p;
                if (*p >= '1' && *p <= '9')
                    group = *p - '0';
            }
            if (group < 0)
                status = append(&result, p, 1);
            else if (match[group].rm_so >= 0)
                status =
                    append(&result, text + match[group].rm_so,
                           (size_t)(match[group].rm_eo - match[group].rm_so));
        }
        offset += (size_t)match[0].rm_eo;
        if (!edit->global)
            break;
        if (match[0].rm_so == match[0].rm_eo) {
            if (offset == line->size)
                break;
            if (!status)
                status = append(&result, line->data + offset++, 1);
        }
    }
    if (!status && *changed)
        status = append(&result, line->data + offset, line->size - offset);
    if (!status && *changed && !result.data) {
        result.data = ucalloc(1, 1);
        if (!result.data)
            status = AETHER_NO_MEMORY;
        else
            result.capacity = 1;
    }
    if (!status && *changed) {
        ufree(line->data);
        *line = result;
    } else {
        ufree(result.data);
    }
    return status;
}

static int emit(const struct bytes *line, bool newline) {
    int status = aether_output_write(&output, line->data, line->size);
    return status || !newline ? status : aether_output_write(&output, "\n", 1);
}

static int run(struct edit *edits, const char *path, uint64_t *line_number,
               bool quiet, bool *quit) {
    struct reader reader = {0};
    int status = input_open(&reader.input, path);
    struct bytes line = {0};
    int64_t size = 0;
    while (!status && !*quit && (size = next_line(&reader, &line)) > 0) {
        ++*line_number;
        bool newline = line.data[line.size - 1] == '\n';
        line.size -= newline;
        line.data[line.size] = 0;
        bool deleted = false;
        for (struct edit *edit = edits; edit && !status; edit = edit->next) {
            bool selected = !edit->line || edit->line == *line_number;
            if (edit->addressed) {
                int matched = regexec(&edit->address, line.data, 0, NULL, 0);
                if (matched != REG_NOMATCH && matched != REG_OK) {
                    status = matched == REG_ESPACE ? AETHER_NO_MEMORY
                                                   : AETHER_INVALID;
                    break;
                }
                selected = matched == REG_OK;
            }
            if (selected == edit->invert)
                continue;
            if (edit->action == 'd') {
                deleted = true;
                break;
            }
            if (edit->action == 'q') {
                *quit = true;
                break;
            }
            if (edit->action == 'p')
                status = emit(&line, newline);
            else {
                bool changed;
                status = replace(edit, &line, &changed);
                if (!status && changed && edit->print)
                    status = emit(&line, newline);
            }
        }
        if (!status && !quiet && !deleted)
            status = emit(&line, newline);
    }
    if (!status && size < 0)
        status = (int)size;
    ufree(line.data);
    reader_close(&reader);
    return status ? error(path, status) : AETHER_OK;
}

int command(int argc, const char *const *argv) {
    bool quiet = false;
    int flags = 0, i = 1, status = 0;
    struct bytes scripts = {0};
    while (i < argc && argv[i][0] == '-' && !status) {
        const char *option = argv[i++];
        if (uequal(option, "--"))
            break;
        if (uequal(option, "-n"))
            quiet = true;
        else if (uequal(option, "-E"))
            flags = REG_EXTENDED;
        else if (uequal(option, "-e") && i < argc) {
            status = append(&scripts, argv[i], strlen(argv[i]));
            ++i;
            if (!status)
                status = append(&scripts, "\n", 1);
        } else
            status = AETHER_INVALID;
    }
    if (!status && !scripts.size && i == argc)
        status = AETHER_INVALID;
    struct edit *edits = NULL;
    if (!status)
        status =
            compile(&edits, scripts.size ? scripts.data : argv[i++], flags);
    ufree(scripts.data);
    if (status) {
        release(edits);
        return error("usage: sed [-n] [-E] [-e SCRIPT] [SCRIPT] [FILE...]",
                     status);
    }
    uint64_t line = 0;
    bool quit = false;
    do {
        status = run(edits, i < argc ? argv[i] : "-", &line, quiet, &quit);
    } while (!status && !quit && ++i < argc);
    release(edits);
    return status;
}
