/*
 * `cli_parse`: argv in, mode/input/output out, and the rules `include/cli.h`
 * states — help and version win wherever they appear, an unknown option is
 * reported where it stands, two modes are named as a conflict, `--` ends the
 * options, `--lsp` takes no script, and everything after the script belongs
 * to the script.
 *
 * Error cases print their `error:` line to stderr, which is the point; the
 * test only reads the result and the parsed fields. Built and run by
 * `./compile.sh test`.
 */

#include <stdio.h>
#include <string.h>

#include "cli.h"

static int failures = 0;

typedef struct {
    const char *what;
    const char *args[8];   /* NULL-terminated, argv[0] included */
    CliParseResult want;
    CliMode mode;
    const char *input;
    const char *output;
} Case;

static void run(const Case *c) {
    const char *argv[9];
    int argc = 0;
    for (; c->args[argc]; argc++) argv[argc] = c->args[argc];
    argv[argc] = NULL;

    CliOptions opts;
    CliParseResult got = cli_parse(argc, (char **)(void *)argv, &opts);

    int bad = 0;
    if (got != c->want) {
        printf("FAIL %s: result %d, wanted %d\n", c->what, (int)got, (int)c->want);
        bad = 1;
    } else if (got == CLI_PARSE_OK) {
        if (opts.mode != c->mode) {
            printf("FAIL %s: mode %d, wanted %d\n", c->what, (int)opts.mode, (int)c->mode);
            bad = 1;
        }
        const char *input = opts.input ? opts.input : NULL;
        const char *output = opts.output ? opts.output : NULL;
        if ((input == NULL) != (c->input == NULL) ||
            (input && strcmp(input, c->input) != 0) ||
            (output == NULL) != (c->output == NULL) ||
            (output && strcmp(output, c->output) != 0)) {
            printf("FAIL %s: input '%s' output '%s', wanted '%s' '%s'\n", c->what,
                   input ? input : "-", output ? output : "-",
                   c->input ? c->input : "-", c->output ? c->output : "-");
            bad = 1;
        }
    }
    if (bad) failures++;
}

int main(void) {
    static const Case cases[] = {
        { "run bytecode", {"oby", "--run-bytecode", "app.obc", "argument", NULL},
          CLI_PARSE_OK, CLI_MODE_RUN_BYTECODE, "app.obc", NULL },
        { "run bytecode needs an artifact", {"oby", "--run-bytecode", NULL},
          CLI_PARSE_ERROR, CLI_MODE_RUN_BYTECODE, NULL, NULL },
        { "compile artifact", {"oby", "--compile", "in.oby", "out.obc", NULL},
          CLI_PARSE_OK, CLI_MODE_COMPILE, "in.oby", "out.obc" },
        { "compile needs output", {"oby", "--compile", "in.oby", NULL},
          CLI_PARSE_ERROR, CLI_MODE_COMPILE, NULL, NULL },
        { "compile conflicts with run modes", {"oby", "--compile", "-check", "in.oby", "out.obc", NULL},
          CLI_PARSE_ERROR, CLI_MODE_COMPILE, NULL, NULL },
        /* A script is required, except for --lsp. */
        { "bare", { "oby", NULL }, CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },
        { "-check without a script", { "oby", "-check", NULL },
          CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },
        { "-- alone", { "oby", "--", NULL }, CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },

        /* Help and version win, wherever they appear. */
        { "-h", { "oby", "-h", NULL }, CLI_PARSE_HELP, CLI_MODE_RUN, NULL, NULL },
        { "--help", { "oby", "--help", NULL }, CLI_PARSE_HELP, CLI_MODE_RUN, NULL, NULL },
        { "-v", { "oby", "-v", NULL }, CLI_PARSE_VERSION, CLI_MODE_RUN, NULL, NULL },
        { "--version", { "oby", "--version", NULL },
          CLI_PARSE_VERSION, CLI_MODE_RUN, NULL, NULL },
        { "-h before a script", { "oby", "-h", "s.oby", NULL },
          CLI_PARSE_HELP, CLI_MODE_RUN, NULL, NULL },
        { "-h after a conflict", { "oby", "-check", "--bundle", "-h", NULL },
          CLI_PARSE_HELP, CLI_MODE_RUN, NULL, NULL },
        { "a conflict already seen is still an error",
          { "oby", "-check", "--bundle", "in", "out", "-h", NULL },
          CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },
        { "an unknown option is not rescued by -h", { "oby", "--bogus", "-h", NULL },
          CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },

        /* The script, and everything after it, is positional. */
        { "run", { "oby", "s.oby", NULL }, CLI_PARSE_OK, CLI_MODE_RUN, "s.oby", NULL },
        { "trailing arguments", { "oby", "s.oby", "a", "-x", "--", NULL },
          CLI_PARSE_OK, CLI_MODE_RUN, "s.oby", NULL },
        { "a script's -h is not ours", { "oby", "s.oby", "-h", NULL },
          CLI_PARSE_OK, CLI_MODE_RUN, "s.oby", NULL },
        { "a lone dash is a script", { "oby", "-", NULL },
          CLI_PARSE_OK, CLI_MODE_RUN, "-", NULL },
        { "-- ends the options", { "oby", "--", "-dash.oby", "a", NULL },
          CLI_PARSE_OK, CLI_MODE_RUN, "-dash.oby", NULL },

        /* The frontend modes. */
        { "-check", { "oby", "-check", "s.oby", "a", NULL },
          CLI_PARSE_OK, CLI_MODE_CHECK, "s.oby", NULL },
        { "-printast", { "oby", "-printast", "s.oby", NULL },
          CLI_PARSE_OK, CLI_MODE_PRINT_AST, "s.oby", NULL },
        { "-printast-all", { "oby", "-printast-all", "s.oby", NULL },
          CLI_PARSE_OK, CLI_MODE_PRINT_AST_ALL, "s.oby", NULL },
        { "-emit", { "oby", "-emit", "s.oby", NULL },
          CLI_PARSE_OK, CLI_MODE_EMIT, "s.oby", NULL },
        { "-disasm", { "oby", "-disasm", "s.oby", NULL },
          CLI_PARSE_OK, CLI_MODE_DISASM, "s.oby", NULL },
        { "-disasm takes script arguments", { "oby", "-disasm", "s.oby", "a", NULL },
          CLI_PARSE_OK, CLI_MODE_DISASM, "s.oby", NULL },
        { "-check -check repeats fine", { "oby", "-check", "-check", "s.oby", NULL },
          CLI_PARSE_OK, CLI_MODE_CHECK, "s.oby", NULL },

        /* Two modes are a conflict. */
        { "-check -printast", { "oby", "-check", "-printast", "s.oby", NULL },
          CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },
        { "-printast -printast-all", { "oby", "-printast", "-printast-all", "s.oby", NULL },
          CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },
        { "--lsp -check", { "oby", "--lsp", "-check", NULL },
          CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },
        { "--lsp --bundle", { "oby", "--lsp", "--bundle", "in", "out", NULL },
          CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },
        { "-emit -check", { "oby", "-emit", "-check", "s.oby", NULL },
          CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },
        { "-disasm -emit", { "oby", "-disasm", "-emit", "s.oby", NULL },
          CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },

        /* --lsp takes no script and no arguments. */
        { "--lsp", { "oby", "--lsp", NULL }, CLI_PARSE_OK, CLI_MODE_LSP, NULL, NULL },
        { "--lsp with a script", { "oby", "--lsp", "s.oby", NULL },
          CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },
        { "--lsp with arguments", { "oby", "--lsp", "a", "b", NULL },
          CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },

        /* --bundle takes exactly entry and output. */
        { "--bundle", { "oby", "--bundle", "in", "out", NULL },
          CLI_PARSE_OK, CLI_MODE_BUNDLE, "in", "out" },
        { "--bundle without an output", { "oby", "--bundle", "in", NULL },
          CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },
        { "--bundle with a third positional",
          { "oby", "--bundle", "in", "out", "x", NULL },
          CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },
        { "--bundle accepts a dash entry after --",
          { "oby", "--bundle", "--", "-in.oby", "out", NULL },
          CLI_PARSE_OK, CLI_MODE_BUNDLE, "-in.oby", "out" },

        /* An unknown option is an error, wherever it stands. */
        { "unknown option", { "oby", "--bogus", NULL },
          CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },
        { "unknown option before the script", { "oby", "--bogus", "s.oby", NULL },
          CLI_PARSE_ERROR, CLI_MODE_RUN, NULL, NULL },
        { "an option after the script is the script's", { "oby", "s.oby", "--bogus", NULL },
          CLI_PARSE_OK, CLI_MODE_RUN, "s.oby", NULL },
    };
    size_t n = sizeof cases / sizeof cases[0];
    for (size_t i = 0; i < n; i++) run(&cases[i]);

    const char *project_args[] = {"oby", "--project", "custom.json", "-check", "s.oby"};
    CliOptions project_options;
    if (cli_parse(5, (char **)(void *)project_args, &project_options) != CLI_PARSE_OK ||
        !project_options.project || strcmp(project_options.project, "custom.json") ||
        project_options.mode != CLI_MODE_CHECK) failures++;
    const char *missing_project[] = {"oby", "--project"};
    if (cli_parse(2, (char **)(void *)missing_project, &project_options) != CLI_PARSE_ERROR) failures++;
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("cli parse ok (%zu cases)\n", n);
    return 0;
}
