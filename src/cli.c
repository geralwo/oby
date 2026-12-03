#include <stdio.h>
#include <string.h>

#include "cli.h"
#include "core/version.h"

/* One row per option: its spellings, whether it picks a mode, what it answers
   (`-h`/`-v` answer instead of running), and its usage row. `--` is not an
   option — the parser matches it by name before the table — but its usage row
   lives here so the table is the single list. Adding a flag (say `-disasm`)
   is one row plus its `CliMode`. */
typedef struct {
    const char *const names[3];   /* spellings, NULL-terminated */
    bool is_mode;
    CliMode mode;
    CliParseResult answer;        /* CLI_PARSE_OK, or HELP / VERSION */
    const char *usage;            /* the usage row's left column */
    const char *help;             /* the usage row's right column */
} CliOption;

static const CliOption OPTIONS[] = {
    { { "--project", NULL }, false, CLI_MODE_RUN, CLI_PARSE_OK,
      "--project <file>", "use an explicit native package project manifest" },
    { { "-check", NULL }, true, CLI_MODE_CHECK, CLI_PARSE_OK,
      "-check", "check the script for errors (parse + typecheck)" },
    { { "-printast", NULL }, true, CLI_MODE_PRINT_AST, CLI_PARSE_OK,
      "-printast", "print the parsed and typed AST" },
    { { "-printast-all", NULL }, true, CLI_MODE_PRINT_AST_ALL, CLI_PARSE_OK,
      "-printast-all", "print the typed AST of the prelude, imports and script" },
    { { "-emit", NULL }, true, CLI_MODE_EMIT, CLI_PARSE_OK,
      "-emit", "write the parsed script back out as OBY" },
    { { "-disasm", NULL }, true, CLI_MODE_DISASM, CLI_PARSE_OK,
      "-disasm", "compile and print the bytecode listing" },
    { { "--lsp", NULL }, true, CLI_MODE_LSP, CLI_PARSE_OK,
      "--lsp", "run as a language server, speaking LSP on stdio" },
    { { "--run-bytecode", NULL }, true, CLI_MODE_RUN_BYTECODE, CLI_PARSE_OK,
      "--run-bytecode <program.obc>", "run bytecode without invoking the compiler" },
    { { "--compile", NULL }, true, CLI_MODE_COMPILE, CLI_PARSE_OK,
      "--compile <script.oby> <output>", "write a bytecode artifact for oby-run" },
    { { "--bundle", NULL }, true, CLI_MODE_BUNDLE, CLI_PARSE_OK,
      "--bundle <script.oby> <output>", "create a standalone executable <output>" },
    { { "--", NULL }, false, CLI_MODE_RUN, CLI_PARSE_OK,
      "--", "end of options; the remaining arguments are positionals" },
    { { "-h", "--help", NULL }, false, CLI_MODE_RUN, CLI_PARSE_HELP,
      "-h, --help", "show this help" },
    { { "-v", "--version", NULL }, false, CLI_MODE_RUN, CLI_PARSE_VERSION,
      "-v, --version", "show the version" },
};
#define OPTION_COUNT (sizeof OPTIONS / sizeof OPTIONS[0])

void cli_usage(FILE *out, const char *prog) {
    fprintf(out, "oby %s - compiler for the OBY scripting language\n\n",
            oby_version_str);
    fprintf(out, "usage: %s [options] <script.oby> [arguments...]\n\n", prog);
    fprintf(out, "options:\n");
    for (size_t i = 0; i < OPTION_COUNT; i++) {
        const CliOption *opt = &OPTIONS[i];
        if (strlen(opt->usage) > 15)   /* long: its help continues on the next line */
            fprintf(out, "  %s\n                 %s\n", opt->usage, opt->help);
        else
            fprintf(out, "  %-15s%s\n", opt->usage, opt->help);
    }
}

/* The option whose spelling is `arg`, or NULL. */
static const CliOption *find_option(const char *arg) {
    for (size_t i = 0; i < OPTION_COUNT; i++) {
        for (size_t j = 0; OPTIONS[i].names[j]; j++) {
            if (strcmp(arg, OPTIONS[i].names[j]) == 0) return &OPTIONS[i];
        }
    }
    return NULL;
}

CliParseResult cli_parse(int argc, char **argv, CliOptions *opts) {
    opts->mode = CLI_MODE_RUN;
    opts->input = NULL;
    opts->output = NULL;
    opts->project = NULL;

    bool options_on = true;
    const CliOption *first_mode = NULL;
    const CliOption *conflict = NULL;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        bool option_like = options_on && arg[0] == '-' && arg[1] != '\0';

        if (option_like && strcmp(arg, "--") == 0) {
            options_on = false;
            continue;
        }
        if (option_like) {
            const CliOption *opt = find_option(arg);
            if (!opt) {
                fprintf(stderr, "error: unknown option '%s'\n", arg);
                return CLI_PARSE_ERROR;
            }
            if (opt->answer != CLI_PARSE_OK) return opt->answer;
            if (!strcmp(arg, "--project")) {
                if (i + 1 >= argc || !argv[i + 1][0] || argv[i + 1][0] == '-') {
                    fprintf(stderr, "error: --project needs a manifest path\n"); return CLI_PARSE_ERROR;
                }
                opts->project = argv[++i];
                continue;
            }
            if (opt->is_mode) {
                if (!first_mode) {
                    first_mode = opt;
                    opts->mode = opt->mode;
                } else if (first_mode->mode != opt->mode) {
                    /* Remembered, not reported: a later `-h` still wins. */
                    conflict = opt;
                }
            }
            continue;
        }

        /* A positional: the script, or --bundle/--compile output. Options are only
           recognized before the first one, so a later `-h` is the script's. */
        options_on = false;
        if (!opts->input) {
            opts->input = arg;
        } else if ((opts->mode == CLI_MODE_BUNDLE || opts->mode == CLI_MODE_COMPILE)) {
            if (!opts->output) {
                opts->output = arg;
            } else {
                fprintf(stderr, "error: %s takes an entry script and an "
                                "output path, not '%s'\n", opts->mode == CLI_MODE_BUNDLE ? "--bundle" : "--compile", arg);
                return CLI_PARSE_ERROR;
            }
        } else {
            break;   /* everything after the script belongs to the script */
        }
    }

    if (conflict) {
        fprintf(stderr, "error: options %s and %s cannot be combined\n",
                first_mode->names[0], conflict->names[0]);
        return CLI_PARSE_ERROR;
    }
    if (opts->mode == CLI_MODE_LSP && opts->input) {
        fprintf(stderr, "error: --lsp takes no script or arguments\n");
        return CLI_PARSE_ERROR;
    }
    if ((opts->mode == CLI_MODE_BUNDLE || opts->mode == CLI_MODE_COMPILE) && !opts->output) {
        fprintf(stderr, "error: %s needs an entry script and an output path\n",
                opts->mode == CLI_MODE_BUNDLE ? "--bundle" : "--compile");
        return CLI_PARSE_ERROR;
    }
    if (opts->mode != CLI_MODE_LSP && !opts->input) {
        fprintf(stderr, "error: no script\n");
        return CLI_PARSE_ERROR;
    }
    return CLI_PARSE_OK;
}
