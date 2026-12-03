#ifndef OBY_CLI_H
#define OBY_CLI_H

#include <stdbool.h>
#include <stdio.h>

/* The command line, apart from the commands themselves: `main.c` decides what
   a mode does, this decides which one it is. Nothing here exits, prints to
   stdout without being asked, or touches the process — `tests/cli_parse_test.c`
   drives it directly.

   The rules, in the order they apply:

   - `-h`/`--help` and `-v`/`--version` answer wherever they appear: whatever
     else the line says, they win (left to right, so `-check --bundle -h`
     prints the help, while `--bogus -h` is the unknown-option error — an
     option that is not an option is reported where it stands).
   - A positional is the script; everything after it belongs to the script,
     unvalidated (`--bundle` and `--compile` take entry and output).
   - Options are recognized only before the first positional.
   - `--` ends the options; what follows is positional even when it starts
     with a dash. It stays visible to `args()`, which is the raw command line.
   - Two different modes in one line are an error. Repeating one is not.
   - `--lsp` takes no script and no arguments. */

typedef enum {
    CLI_MODE_RUN,           /* compile and run the script (the default) */
    CLI_MODE_CHECK,         /* -check: stop after the frontend */
    CLI_MODE_PRINT_AST,     /* -printast: stop after the frontend, print the tree */
    CLI_MODE_PRINT_AST_ALL, /* -printast-all: ... every loaded file's tree */
    CLI_MODE_EMIT,          /* -emit: stop after the frontend, print the source */
    CLI_MODE_DISASM,        /* -disasm: compile, print the bytecode listing */
    CLI_MODE_LSP,           /* --lsp: speak LSP on stdio */
    CLI_MODE_RUN_BYTECODE, /* --run-bytecode: execute a compiled artifact */
    CLI_MODE_COMPILE,       /* --compile: write a standalone bytecode artifact */
    CLI_MODE_BUNDLE,        /* --bundle: write a standalone executable */
} CliMode;

typedef struct {
    CliMode     mode;
    const char *input;   /* the script; NULL only for --lsp */
    const char *project; /* explicit project manifest; otherwise discover from source */
    const char *output;  /* --bundle executable or --compile artifact output */
} CliOptions;

typedef enum {
    CLI_PARSE_OK,
    CLI_PARSE_HELP,      /* -h/--help: print the usage to stdout, exit 0 */
    CLI_PARSE_VERSION,   /* -v/--version: print the version to stdout, exit 0 */
    CLI_PARSE_ERROR,     /* the message is on stderr; the usage follows it */
} CliParseResult;

/* Parse `argv`. On CLI_PARSE_ERROR the one `error:` line has been printed to
   stderr; the caller prints the usage after it, to stderr. */
CliParseResult cli_parse(int argc, char **argv, CliOptions *opts);

/* The usage text: stdout for `-h`, stderr after an error. */
void cli_usage(FILE *out, const char *prog);

#endif // OBY_CLI_H
